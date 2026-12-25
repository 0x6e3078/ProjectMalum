// The desktop without a monitor. test_addon_hold.py takes the functions of display_bcm2712.cpp as they are
// (addon_hold.inc); the monitor, the mode setting and the clients of IOMobileFramebuffer are models. A read
// or write of the HVS while no output has run yet ends the test: on the Pi such a store never completes.
#include "addon_slot.h"
#include "display_bcm2712.hpp"
#include "display_hotplug.hpp"
#include "display_scanout.hpp"
#include "display_scanout_ring.hpp"
#include "vc_mailbox.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <new>

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

namespace malum::display {

using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNoSpace = 1;
struct OSObject {};
struct IOMemoryDescriptor {
    int refs = 1;
};
struct IOService {
    bool connected = true;
};
struct IOLock {
    bool held = false;
};

uint64_t g_now = 1000000ULL;
uint64_t now_usec() noexcept {
    return g_now;
}
void kpi_IOLockLock(IOLock *l) noexcept {
    CHECK(!l->held);
    l->held = true;
}
void kpi_IOLockUnlock(IOLock *l) noexcept {
    CHECK(l->held);
    l->held = false;
}
void kpi_clock_get_uptime(uint64_t *out) noexcept {
    *out = g_now;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) noexcept {
    *out = ns / 1000u;
}
constexpr int kThreadUnint = 0;
int kpi_IOLockSleepDeadline(IOLock *, void *, uint64_t deadline, int) noexcept {
    g_now = deadline;
    return 0;
}
int g_connected_at_sleep = -1; // the connection that macOS saw during hp_connect()'s long wait
void kpi_IOSleep(uint32_t ms) noexcept;
void kpi_OSObject_retain(const OSObject *o) noexcept {
    ++reinterpret_cast<IOMemoryDescriptor *>(const_cast<OSObject *>(o))->refs;
}
void kpi_OSObject_release(const OSObject *o) noexcept {
    --reinterpret_cast<IOMemoryDescriptor *>(const_cast<OSObject *>(o))->refs;
}
void kpi_IORegistryEntry_setPropBool(IOService *s, const char *, bool on) noexcept {
    s->connected = on;
}
template <class... A> void klog(const char *, A...) noexcept {}
void mem_copy(void *to, const void *from, size_t n) noexcept {
    std::memcpy(to, from, n);
}
void mem_zero(void *to, size_t n) noexcept {
    std::memset(to, 0, n);
}
void cpu_cache_clean_inv(const void *, size_t) noexcept {}

namespace platform {
struct UncachedDmaRegion {
    IOMemoryDescriptor *desc = nullptr;
    uintptr_t uncached_va = 0u;
    uint64_t phys = 0ULL;
    size_t size_bytes = 0u;
    bool valid() const noexcept { return phys != 0ULL; }
    bool alloc_scanout(size_t bytes, size_t) noexcept {
        static uint64_t next = 0x90000000ULL;
        phys = next += 0x4000000ULL;
        size_bytes = bytes;
        return true;
    }
    void release() noexcept { *this = {}; }
    template <class T> T *as() noexcept { return reinterpret_cast<T *>(uncached_va); }
};
} // namespace platform

struct DisplayState {
    FramebufferDesc fb{};
    IOMemoryDescriptor *fb_md = nullptr;
    uint8_t *fb_pixels = nullptr;
    IOLock *fb_lock = nullptr, *mode_lock = nullptr;
    uint32_t fb_frame_bytes = 0u;
    bool fb_double_buffered = false, fb_is_firmware = false, fb_dram = false, kms_active = false;
    bool hvs_cursor_ready = false, blanked = false, offscreen = false;
    bool scan_pending = false, scan_broken = false, secondary = false, has_edid = false;
    uint8_t edid_raw[mbox::kEdidMaxBytes]{};
    uint32_t edid_len = 0u, mode_count = 1u, timing_id_base = 0u;
    mbox::EdidMode edid_mode{};
    mbox::EdidTiming active_kms_timing{};
    uint64_t digital_out_state = 0u, scan_arm_us = 0ULL, scan_address = 0ULL;
    uint32_t hvs_ch = 0u, hvs_primary[8]{}, list_frcnt = 0u, scan_arm_frcnt = 0u, fb_phys_gen = 1u;
    uint32_t port = 0u, firmware_index = 0u;
    Raster scan_layout{};
    platform::UncachedDmaRegion cursor_memory{}, scan1{}, scan_more[2]{};
    cursor::Storage cursor_storage{};
    cursor::Snapshot pointer{};
    ring::Ring flips{};
    uint8_t scan_target = 0u, scan_alloc_failed = 0u;
    uintptr_t scan_owner = 0u;
    ScanoutStats scan_stats{};
    void *mfb_instance = nullptr;
    struct {
        struct {
            void flipped_to(uint32_t, uint64_t) noexcept {}
        } queue;
        struct {
            uint64_t frame = 0ULL;
        } clock;
    } info;
};
DisplayState g_primary, g_secondary;

// The HVS has no list to give before its first output.
struct Hvs {
    uint32_t rd32(uint32_t) const noexcept {
        CHECK(!g_primary.offscreen);
        return 1u << 13; // running, the lists are not ours
    }
} g_hvs;
uint32_t hvs_status_reg(uint32_t) noexcept {
    return 0u;
}
uint32_t hvs_dl_reg(uint32_t) noexcept {
    return 4u;
}
uint32_t hvs_lptrs_reg(uint32_t) noexcept {
    return 8u;
}
constexpr uint32_t kHvs6DlistOff = 0x4000u;
int list_number(bool, uint32_t) noexcept {
    return -1;
}
unsigned g_lists = 0; // display lists written
void commit_planes_locked(DisplayState &d) noexcept {
    CHECK(d.fb_lock->held);
    if (d.hvs_cursor_ready) ++g_lists;
}
void hvs_cursor_init(DisplayState &d) noexcept {
    CHECK(!d.offscreen);
    d.hvs_cursor_ready = d.kms_active;
}
bool frame_info_sample_locked(DisplayState &) noexcept {
    return false;
}
void frame_info_wake() noexcept {}
unsigned configured_scanout_buffers() noexcept {
    return 3u;
}
platform::UncachedDmaRegion *scan_region(DisplayState &d, uint32_t i) noexcept {
    return i == 1u ? &d.scan1 : i - 2u < 2u ? &d.scan_more[i - 2u] : nullptr;
}
uint64_t scan_phys(DisplayState &d, uint32_t i) noexcept {
    return i ? scan_region(d, i)->phys : d.fb.phys_addr;
}
void scanout_single_locked(DisplayState &d) noexcept {
    d.scan_broken = true;
}
constexpr uint64_t kScanPollNs = 250000ULL;

platform::UncachedDmaRegion g_kms_fb0{};
uint64_t g_desktop_swap = 0ULL;
constexpr uint64_t kAddonAwayUs = 30000000ULL;
uint64_t g_addon_seen_us = 0ULL;
bool g_addon_holds = false;
bool g_dual = true;
bool dual_displays_published() noexcept {
    return g_dual;
}
bool dual_swaps_active() noexcept {
    return false;
}
constexpr unsigned kOffBlankList = 2u;
uint8_t g_display_off = 0u;

// The clients of IOMobileFramebuffer
struct MfbUcState {
    DisplayState *display = &g_primary;
    hotplug::KnownState known{};
};
MfbUcState *uc_state(void *uc) noexcept {
    return static_cast<MfbUcState *>(uc);
}
hotplug::NotifyTable<void> g_notify{};
IOLock g_notify_lock_memory;
IOLock *g_notify_lock = &g_notify_lock_memory;
uint32_t g_notify_logs = 0u;
bool g_queue_full = false;
unsigned g_messages = 0;
uint64_t g_heard = 99u;
IOReturn kpi_IOUserClient_sendAsyncResult64WithOptions(uint64_t *, IOReturn, uint64_t *a, uint32_t n,
                                                       uint32_t) noexcept {
    CHECK(g_notify_lock->held && n == 2u);
    if (g_queue_full) return kIOReturnNoSpace;
    ++g_messages;
    g_heard = a[0] | a[1] << 32;
    return kIOReturnSuccess;
}

// The monitor and the mode setting
bool g_monitor = false, g_edid_ok = true, g_mode_ok = true;
bool g_firmware_blanks = false;
constexpr uint32_t kTimingIdBase = 1u;
uint32_t g_hp_port = 0u, g_hp_mode_list_gen = 0u, g_display_count = 1u;
bool g_edid_from_ddc = false;
void build_display_mode_table(DisplayState &) noexcept {}
void publish_mode_properties(DisplayState &, IOService *) noexcept {}
void audio_sink_ready(uint32_t, const uint8_t *, uint32_t) noexcept {}
bool parse_boot_res_arg(uint32_t &, uint32_t &) noexcept {
    return false;
}
bool hvs_output_running() noexcept {
    return g_primary.kms_active;
}
bool kms_apply_mode(DisplayState &d, const mbox::EdidTiming &t) noexcept {
    CHECK(d.digital_out_state == 0u); // macOS has stopped to present
    CHECK(d.mode_lock->held);         // and chooses no other mode meanwhile
    if (!g_mode_ok) return false;
    d.offscreen = false;
    d.kms_active = d.hvs_cursor_ready = d.fb_dram = d.fb_is_firmware = true;
    d.fb.width = t.width;
    d.fb.height = t.height;
    d.active_kms_timing = t;
    d.flips.restart();
    ++d.fb_phys_gen;
    return true;
}
bool hp_bring_up(const mbox::EdidMode &, mbox::FramebufferInfo &) noexcept {
    return false;
}
bool hp_switch_fb(const mbox::FramebufferInfo &) noexcept {
    return false;
}
struct HvsPlane {
    uint64_t address;
    uint32_t width, height;
};
struct Channel {
    uint32_t list = 0u;
    bool running() const noexcept { return false; }
};
Channel c0_channel_snapshot(uint32_t) noexcept {
    return {};
}
bool read_c0_linear_plane(uint32_t, uint32_t, HvsPlane &, uint32_t &) noexcept {
    return false;
}
bool driver_scan_buffer(DisplayState &, uint64_t) noexcept {
    return false;
}
namespace hdmi_kms {
bool is_supported() noexcept {
    return true;
}
void disable_port(uint32_t) noexcept {}
} // namespace hdmi_kms
enum class ConnectKind : uint8_t { kFresh, kSwap, kFirstEdid };

void kpi_IOSleep(uint32_t ms) noexcept {
    g_now += ms * 1000ULL;
    if (ms >= 1000u) g_connected_at_sleep = static_cast<int>(g_primary.digital_out_state);
}

} // namespace malum::display

namespace malum::hdmi_audio {
void invalidate_link(uint32_t) noexcept {}
} // namespace malum::hdmi_audio

namespace malum::mbox {
void head(uint8_t *out) noexcept {
    static constexpr uint8_t kHeader[8] = {0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u};
    std::memset(out, 7, 32);
    std::memcpy(out, kHeader, 8);
}
DdcProbe probe_ddc(uint32_t port, uint8_t out[32], uint32_t *) noexcept {
    if (!display::g_monitor || port) return DdcProbe::kNoAnswer;
    head(out);
    return DdcProbe::kEdid;
}
bool read_ddc_edid_on_port(uint32_t, uint8_t out[kEdidMaxBytes], uint32_t *len, uint32_t *) noexcept {
    std::memset(out, 0, kEdidMaxBytes);
    head(out);
    *len = 128u;
    return display::g_edid_ok;
}
bool parse_edid_full(const uint8_t *, uint32_t, EdidMode &m) noexcept {
    m = {};
    m.width = 2560u;
    m.height = 1440u;
    m.refresh_mhz = 60000u;
    m.timing_count = 1u;
    m.timings[0].width = 2560u;
    m.timings[0].height = 1440u;
    m.timings[0].pclk_hz = 241500000u;
    m.timings[0].flags = kEdidFlagHasDtd;
    return true;
}
void compute_cvt_rb_timing(uint32_t w, uint32_t h, uint32_t, EdidTiming &t) noexcept {
    t = {};
    t.width = static_cast<uint16_t>(w);
    t.height = static_cast<uint16_t>(h);
    t.pclk_hz = 138500000u;
}
uint32_t get_num_displays() noexcept {
    return 1u;
}
bool get_edid_block(uint32_t, uint8_t[128]) noexcept {
    return false;
}
bool blank_screen(bool) noexcept {
    return display::g_firmware_blanks;
}
bool blank_screen_on_display(uint32_t, bool) noexcept {
    return display::g_firmware_blanks;
}
} // namespace malum::mbox

namespace malum::display {
#include "addon_hold.inc"
} // namespace malum::display

using namespace malum::display;

namespace {

constexpr uintptr_t kServer = 0x1000u, kAddon = 0x2000u;
constexpr uint32_t kFrame = 1920u * 1080u * 4u;
uint8_t g_pixels[64];
IOLock g_lock, g_mode_lock;
IOService g_service;
IOMemoryDescriptor g_fallback, g_fb0_desc;
MfbUcState g_client;
hotplug::Monitor g_mon;
bool g_reads = false; // the add-on is there

// A start without a monitor, as register_display() leaves it. With one connector (malum_dual_hdmi=0) the
// packer's buffer stays: 1024x768, one buffer.
void start(bool dual) noexcept {
    g_primary.~DisplayState();
    new (&g_primary) DisplayState;
    auto &d = g_primary;
    g_dual = dual;
    g_monitor = g_reads = g_addon_holds = g_queue_full = g_firmware_blanks = false;
    g_edid_ok = g_mode_ok = true;
    g_addon_seen_us = 0ULL;
    g_messages = g_lists = 0u;
    g_heard = 99u;
    g_connected_at_sleep = -1;
    g_lock = g_mode_lock = g_notify_lock_memory = {};
    g_service = {false};
    g_fallback = g_fb0_desc = {};
    g_kms_fb0 = {&g_fb0_desc, reinterpret_cast<uintptr_t>(g_pixels), 0x50000000ULL, 4096u * 2160u * 4u};
    d.scan1 = {nullptr, reinterpret_cast<uintptr_t>(g_pixels), 0x54000000ULL, 4096u * 2160u * 4u};
    d.fb = {0x7f000000ULL, 1024u, 768u, 4096u, 1024u * 768u * 4u};
    d.fb_md = &g_fallback;
    d.fb_lock = &g_lock;
    d.mode_lock = &g_mode_lock;
    d.mfb_instance = &g_service;
    if (dual) {
        d.fb_dram = true;
        offscreen_desktop(d);
        CHECK(d.offscreen && d.fb.width == 1920u && d.fb.height == 1080u && d.fb.stride == 7680u);
        CHECK(d.fb.phys_addr == g_kms_fb0.phys && d.fb_frame_bytes == kFrame && d.fb.size >= kFrame);
        CHECK(g_fallback.refs == 0 && g_fb0_desc.refs == 2);
    }
    g_mon = {};
    g_mon.boot(false, false, {});
    g_notify = {};
    g_client = {};
    static int port;
    CHECK(g_notify.register_port(&g_client, hotplug::kNotifyHotPlug, static_cast<void *>(&port),
                                 [](void *) {}) == 0);
    CHECK(g_notify.set_notify(&g_client, 1u, 2u, hotplug::kNotifyHotPlug,
                              [](void *, uint64_t, uint64_t, uint64_t *) {}) == 0);
}

// GetDigitalOutState
void ask() noexcept {
    g_client.known.learned(g_primary.digital_out_state);
}

// One round of hp_thread()
void round() noexcept {
    const uint32_t interval = g_dual ? 1000u : g_mon.poll_interval_ms();
    g_now += interval * 1000ULL;
    addon_scanout out{};
    if (g_reads) CHECK(addon_view(out));
    kpi_IOLockLock(g_notify_lock);
    resend_hotplug_locked();
    kpi_IOLockUnlock(g_notify_lock);
    if (g_dual) {
        poll_dual_connector(g_primary, g_mon, interval);
        follow_addon(g_mon.state);
    } else {
        const ModeGuard guard(g_primary);
        uint8_t raw[32];
        const bool there = malum::mbox::probe_ddc(0u, raw, nullptr) == malum::mbox::DdcProbe::kEdid;
        const auto seen = there ? hotplug::edid_id_from(raw, 0u) : hotplug::EdidId{};
        hotplug::EdidId id{};
        switch (g_mon.on_probe(there, seen, interval)) {
        case hotplug::Event::kNone:
            follow_addon(g_mon.state);
            break;
        case hotplug::Event::kDisconnect:
            if (!hold_for_addon()) hp_set_connection(0u);
            break;
        default:
            if (hp_connect(ConnectKind::kFresh, 0u, id))
                g_mon.connected(id);
            else
                g_mon.scanout_failed(id.valid ? id : seen);
            break;
        }
    }
    CHECK(!g_lock.held && !g_mode_lock.held && !g_notify_lock->held);
    CHECK(g_service.connected == (g_primary.digital_out_state != 0u));
}
void rounds(unsigned n) noexcept {
    while (n--)
        round();
}
bool on() noexcept {
    return g_primary.digital_out_state != 0u;
}

// WindowServer shows a picture; the add-on sees that very buffer.
void frame() noexcept {
    ScanoutBuffer b{};
    addon_scanout before{}, after{};
    CHECK(addon_view(before));
    CHECK(scanout_acquire_for_display(g_primary, kServer, 45000u, b, 4u) == ScanoutResult::kOk);
    CHECK(b.phys != before.phys && b.size == g_primary.fb.stride * g_primary.fb.height);
    CHECK(scanout_flip_for_display(g_primary, kServer, b.index, nullptr) == ScanoutResult::kOk);
    CHECK(addon_view(after) && after.phys == b.phys && after.flip == before.flip + 1u);
    CHECK(after.width == g_primary.fb.width && after.pitch == g_primary.fb.stride);
}

void without_an_addon(bool dual) noexcept {
    start(dual);
    ask();
    rounds(100);
    CHECK(!on() && !g_messages && g_primary.offscreen == dual);
    g_monitor = true;
    rounds(3);
    CHECK(on() && g_messages == 1u && g_heard == 1u && !g_primary.offscreen && g_connected_at_sleep == -1);
    g_monitor = false;
    rounds(4);
    CHECK(!on() && g_messages == 2u && g_heard == 0u && !g_addon_holds);
}

void empty_start(bool dual) noexcept {
    start(dual);
    ask();
    g_reads = true;
    round();
    CHECK(on() && g_addon_holds && g_messages == 1u && g_heard == 1u);
    for (unsigned i = 0; dual && i < 50; ++i)
        frame();
    CHECK(g_primary.flips.count == (dual ? 3u : 2u) && !g_primary.scan_broken && !g_lists);
    addon_scanout out{};
    CHECK(addon_target(kAddon, out) == ScanoutResult::kUnavailable);

    // a monitor takes over: macOS sees the display go first, for a second
    g_monitor = true;
    rounds(3);
    CHECK(on() && !g_addon_holds && g_connected_at_sleep == 0 && g_messages == 3u && g_heard == 1u);
    CHECK(!g_primary.offscreen && g_primary.fb.width == 2560u && g_primary.kms_active);

    // and leaves again, but the desktop stays while the add-on reads it, and 30 s longer
    g_monitor = false;
    rounds(6);
    CHECK(on() && g_addon_holds && g_messages == 3u);
    g_reads = false;
    rounds(27);
    CHECK(on());
    rounds(6);
    CHECK(!on() && !g_addon_holds && g_messages == 4u && g_heard == 0u);
    g_reads = true;
    round();
    CHECK(on() && g_addon_holds && g_messages == 5u);
}

// A monitor that cannot be driven, and then leaves: the add-on gets its desktop back.
void failed_monitor(bool dual) noexcept {
    for (const bool edid : {false, true}) {
        start(dual);
        ask();
        g_reads = true;
        rounds(2);
        CHECK(on());
        g_edid_ok = !edid;
        g_mode_ok = edid;
        g_monitor = true;
        rounds(12);
        if (g_edid_ok || dual) CHECK(!on() && g_primary.offscreen == dual);
        g_monitor = false;
        rounds(6);
        CHECK(on() && g_addon_holds);
        if (dual) frame();
    }
}

void missed_messages() noexcept {
    // armed after the change it did not see
    start(true);
    ask();
    g_primary.digital_out_state = 1u;
    g_service.connected = true;
    g_mon.connected({});
    round();
    CHECK(g_messages == 1u && g_heard == 1u && !g_client.known.outdated(1u));
    round();
    CHECK(g_messages == 1u); // once
    // a full queue: again until it gets through
    g_queue_full = true;
    hp_set_connection(0u);
    rounds(3);
    CHECK(g_heard == 1u);
    g_queue_full = false;
    round();
    CHECK(g_messages == 2u && g_heard == 0u);
    // nobody has asked yet: nothing to correct
    start(true);
    g_primary.digital_out_state = 1u;
    g_service.connected = true;
    round();
    CHECK(!g_messages);
}

// macOS asks for power-off while no output runs. The refusal must not leave the next monitor dark.
void refused_power_off() noexcept {
    start(true);
    CHECK(!set_display_blank(g_primary, true) && !g_primary.blanked);
    g_firmware_blanks = true;
    CHECK(set_display_blank(g_primary, true) && !g_primary.blanked);
    g_firmware_blanks = false;
    g_monitor = true;
    rounds(3);
    g_primary.cursor_memory = g_kms_fb0;
    CHECK(on() && !g_primary.blanked);
    CHECK(set_display_blank(g_primary, true) && g_primary.blanked && g_lists == 1u);
    CHECK(set_display_blank(g_primary, false) && !g_primary.blanked);
}

} // namespace

int main() {
    for (const bool dual : {true, false}) {
        without_an_addon(dual);
        empty_start(dual);
        failed_monitor(dual);
    }
    missed_messages();
    refused_power_off();
    std::puts("add-on hold: ok");
}
