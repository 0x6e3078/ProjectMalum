/* Raspberry Pi 5 (BCM2712) Display bring-up for macOS 27.2.1 (vma2).
 *
 * Provides:
 *   1. Live VideoCore HDMI (or reserved 1024x768x32 fallback) framebuffer + IOBootFramebuffer.
 *   2. `MalumPi5MobileFramebuffer` (IOMobileFramebuffer subclass) +
 *      `IOMobileFramebufferMalumUserClient` (IOSurface scanout to the selected display)
 *      so macOS 27 WindowServer / SkyLight / QuartzCore composites frames natively.
 */

#include "display_bcm2712.hpp"
#include "addon_slot.h"
#include "boot_device.hpp"
#include "display_modes.hpp"
#include "display_software_frame.hpp"
#include "display_swap.hpp"
#include "display_scanout.hpp"
#include "display_scanout_ring.hpp"
#include "display_underscan.hpp"
#include "hvs_plane.hpp"
#include "display_firmware_scanout.hpp"
#include "hdmi_kms_bcm2712.hpp"
#include "hdmi_audio_bcm2712.hpp"
#include "display_hotplug.hpp"
#include "display_frame_info.hpp"
#include "vc_mailbox.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"
#include "v3d71_hw.hpp"

namespace malum::display {

namespace {

// setConsoleInfo() op that updates the running console without replacing the
// physical boot record IOBootFramebuffer uses.
inline constexpr uint32_t kPEGraphicsMode = 1u;
inline constexpr uint32_t kProvInstanceSize = 0x180u;
inline constexpr uint32_t kMfbInstanceSize = 0x2000u;
inline constexpr uint32_t kUcInstanceSize = 0x280u;

CustomMetaClass g_prov_meta{};
uint64_t *g_prov_vptr = nullptr;
void *g_prov_instance = nullptr;
IOService *g_boot_fb = nullptr;
uint32_t g_display_count = 1u;
/* Logical display mode table (for TimingElements + sel=23 set_digital_out_mode) */
struct DisplayModeEntry {
    uint32_t timing_id;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint16_t h_blank;
    uint16_t h_fp;
    uint16_t h_sw;
    uint16_t v_blank;
    uint16_t v_fp;
    uint16_t v_sw;
    uint32_t pclk_hz;
    uint8_t flags;
    uint8_t vic;
    bool preferred;
};

inline constexpr uint32_t kMaxModes = 32u;
inline constexpr uint32_t kTimingIdBase = 1000u;
inline constexpr uint32_t kColorIdBase = 100u;
inline constexpr uint32_t kColorIdHdr = 101u;
inline constexpr uint32_t kGammaTableSize = 0xc0cu;

struct DisplayState {
    FramebufferDesc fb{};
    IOMemoryDescriptor *fb_md = nullptr;
    IOMemoryMap *fb_map = nullptr;
    uint8_t *fb_pixels = nullptr;
    IOLock *fb_lock = nullptr;
    bool fb_double_buffered = false;
    uint32_t fb_back_idx = 0u;
    uint32_t fb_frame_bytes = 0u;
    uint32_t hdr_white = hdr::usual_white; /* nits of SDR white, set by macOS */
    uint64_t vsync_flips = 0ULL;
    uint64_t last_flip_us = 0ULL;
    uint64_t frame_dt_accum_us = 0ULL;
    uint8_t edid_raw[mbox::kEdidMaxBytes]{};
    uint32_t edid_len = 0u;
    bool has_edid = false;
    mbox::EdidMode edid_mode{};
    DisplayModeEntry modes[kMaxModes]{};
    uint32_t mode_count = 0u;
    uint32_t active_timing_id = kTimingIdBase;
    uint32_t active_color_id = kColorIdBase;
    uint32_t logical_w = 1920u;
    uint32_t logical_h = 1080u;
    uint32_t canvas_w = 0u;
    uint32_t canvas_h = 0u;
    uint32_t fb_generation = 1u;
    bool fb_is_firmware = false;
    bool fb_dram = false;
    bool kms_active = false;
    IOLock *mode_lock = nullptr; /* one change of monitor or mode at a time, see ModeGuard */
    mbox::EdidTiming active_kms_timing{};
    uint32_t active_refresh_mhz = 60000u;
    uint32_t fb_phys_gen = 1u;               /* bumped whenever g_primary.fb moves or changes size */
    uint64_t digital_out_state = 1u;         /* IOMobileFramebufferGetDigitalOutState: 1 = connected */
    uint32_t timing_id_base = kTimingIdBase; /* TimingElements IDs; new range for a new mode list */
    platform::UncachedDmaRegion scan1_retired{};
    IOMemoryDescriptor *fb_md_retired = nullptr; /* previous framebuffer, freed one change later */
    IOMemoryMap *fb_map_retired = nullptr;
    uint32_t color_remap_mode = 0u;
    uint8_t *gamma_table = nullptr;
    bool gamma_valid = false;
    bool hvs_cursor_ready = false;
    bool blanked = false;   /* display sleep: every new list is empty (fb_lock) */
    bool offscreen = false; /* no output since the start: a flip only picks the buffer (fb_lock) */
    uint32_t hvs_ch = 0u;
    uint32_t hvs_orig_dl = 0u;
    uint32_t hvs_active_slot = 0u;
    uint32_t hvs_primary[8]{};
    Raster scan_layout{};             // shared by the desktop flip and later cursor-only lists
    underscan::Setting underscan{};   // boot-arg fallback, independent of WindowServer
    scanout::Rect swap_destination{}; // layer 0 of the last swap: the Displays slider
    platform::UncachedDmaRegion cursor_memory{};
    cursor::Storage cursor_storage{};
    cursor::Snapshot pointer{};
    void *mfb_instance = nullptr;
    uint32_t mfb_display_id = 1u;
    platform::UncachedDmaRegion scan1{};
    platform::UncachedDmaRegion scan_more[2]{};         // buffers 2 and 3 (malum_scanout_buffers=3|4)
    platform::UncachedDmaRegion scan_more_retired[2]{}; // freed one change later, as scan1_retired
    ring::Ring flips{};             /* which buffer each list scans; flips.armed: the newest armed one */
    uint8_t scan_target = 0u;       /* buffers wanted (boot-arg), 0 until the first setup */
    uint8_t scan_alloc_failed = 0u; /* bit mask of buffers that could not be allocated for this mode */
    uint32_t list_frcnt = 0u;       /* FRCNT when the newest list was armed (flip or cursor) */
    uint64_t scan_arm_us = 0ULL;    /* when the newest flip was armed */
    uint64_t scan_address = 0;      // expected primary plane address
    uint32_t scan_arm_frcnt = 0u;   /* SCALER6_DISPX_STATUS.FRCNT when it was armed */
    bool scan_pending = false;      /* armed, not yet known to be taken over by HVS6 */
    bool scan_broken = false;       /* setup failed or a flip was never taken over: single buffer */
    uintptr_t scan_owner = 0u;      /* the one client that flips (WindowServer's) */
    ScanoutStats scan_stats{};
    uint32_t port = 0u;
    uint32_t firmware_index = 0u;
    bool secondary = false;
    bool fixed_timing = false;
    bool present_failed = false;
    uint32_t rejected_presents = 0u;
    /* a surface whose picture WindowServer draws straight into the back buffer (present_lock) */
    uint32_t direct_state = 0u;  /* 0 none, 1 being drawn, 2 handed over, waiting for its swap,
                                    * 3 swapped, shown as soon as its GPU job is done */
    bool direct_swapped = false; /* its swap came while it was still being drawn (state 1) */
    uint64_t direct_seq = 0ULL;  /* that job (uAPI v2 seqno), 0: done already */
    ConversionHistory conversions{};
    bool direct_closed = false; /* a mode change: no buffer is handed out (present_lock) */
    uint32_t direct_sid = 0u;
    uint32_t direct_index = 0u;
    uint32_t direct_gen = 0u;
    uint32_t direct_shown = 0u; /* the surface of the last flip, if it came this way */
    uint64_t direct_time = 0ULL;
    uint64_t direct_acquired = 0ULL; /* when its buffer was handed out */
    uint64_t direct_finished = 0ULL; /* when the picture was handed over (0: not yet) */
    DirectStats direct_stats{};      /* present_lock; read without it, word by word */
    uint64_t direct_flips = 0ULL;
    uint64_t direct_skips = 0ULL;
    IOLock *present_lock = nullptr;
    frameinfo::Display info{}; /* fb_lock */
};

DisplayState g_primary;
DisplayState g_secondary;

/* malum_display_off: each bit brings one earlier behaviour back, to compare both on one image. */
constexpr unsigned kOffCursorFirst = 1u; /* the pointer waits for its swap's desktop frame */
constexpr unsigned kOffBlankList = 2u;   /* display sleep only asks the firmware to blank */
constexpr unsigned kOffFrameInfo = 4u;   /* WindowServer is not told when its swaps are shown */
uint8_t g_display_off = 0u;
SwapTimes g_swap_times{};
uint64_t g_desktop_swap = 0ULL; /* addon_scanout::swap, for the first display */

// Scanout buffer `index` other than the framebuffer (buffer 0): scan1, then scan_more.
platform::UncachedDmaRegion *scan_region(DisplayState &d, uint32_t index) noexcept {
    if (index == 1u) return &d.scan1;
    return index - 2u < 2u ? &d.scan_more[index - 2u] : nullptr;
}

// Is `address` (low 32 bits as in a plane's PTR word, or a full address) one of the driver's buffers?
bool driver_scan_buffer(DisplayState &d, uint64_t address) noexcept {
    for (uint32_t i = 1u; i < ring::kMaxBuffers; ++i) {
        const auto *r = scan_region(d, i);
        if (r->valid() && (address == r->phys || address == static_cast<uint32_t>(r->phys))) return true;
    }
    return false;
}

// The previously retired extra buffers, to release outside fb_lock.
struct RetiredScans {
    platform::UncachedDmaRegion regions[3]{};
    void release() noexcept {
        for (auto &r : regions)
            r.release();
    }
};

/* Under fb_lock, for a new framebuffer of `frame_bytes`: every extra buffer too small for it is retired
 * (scanout_setup allocates it again on the next acquire). Returns what the change before retired. */
RetiredScans retire_small_scans_locked(DisplayState &d, size_t frame_bytes) noexcept {
    RetiredScans old{};
    for (uint32_t i = 1u; i < ring::kMaxBuffers; ++i) {
        auto &retired = i == 1u ? d.scan1_retired : d.scan_more_retired[i - 2u];
        auto &live = *scan_region(d, i);
        old.regions[i - 1u] = retired;
        retired = platform::UncachedDmaRegion{};
        if (live.valid() && live.size_bytes < frame_bytes) {
            retired = live;
            live = platform::UncachedDmaRegion{};
        }
    }
    d.scan_alloc_failed = 0u;
    d.flips.restart();
    return old;
}

/* The displays that surfaces were swapped to. Never held while something waits. */
IOLock *g_swaps_lock = nullptr;
bool g_two_direct = false; /* malum_dual_direct: draw directly with two displays too */
/* malum_hdr=1. Where a resolution lists SDR and HDR10, macOS takes HDR10 by itself. Its switch goes back to SDR only
 * where WindowServer sees no VM (malum_hv_vmm_present_hook). The picture goes out with 8 bits per color, although
 * CTA-861-G (table 14, note 5) allows the colors of BT.2020 only with 10 or 12. */
bool g_hdr = false;
bool g_hdr_ten_bits = false; /* malum_hdr=3: with 10. Right rate on an M28U, colors washed out */
SurfaceDisplays g_surface_displays{};
IOLock *g_dual_lock = nullptr;
uintptr_t g_dual_owner = 0;
task_t g_dual_task = nullptr;
bool g_dual_published = false;
bool g_secondary_prepared = false;

// An add-on that shows this desktop on another GPU's monitor calls addon_view() all the time. One that
// restarts must not lose the display.
// From Pectin PR #48 (github.com/Cosmo/pectin/pull/48) by Jeff Geerling, MIT, as are hold_for_addon() and follow_addon().
constexpr uint64_t kAddonAwayUs = 30000000ULL;
uint64_t g_addon_seen_us = 0ULL;
bool g_addon_holds = false; // no monitor, but connected for macOS because of the add-on

bool addon_watching() noexcept {
    const uint64_t seen = __atomic_load_n(&g_addon_seen_us, __ATOMIC_ACQUIRE);
    return seen != 0ULL && now_usec() - seen < kAddonAwayUs;
}

bool dual_displays_published() noexcept {
    return __atomic_load_n(&g_dual_published, __ATOMIC_ACQUIRE);
}

bool dual_swaps_active() noexcept {
    return __atomic_load_n(&g_dual_owner, __ATOMIC_ACQUIRE) != 0u;
}

void register_dual_boot_display(bool enabled) noexcept;
struct MfbUcState;
IOReturn present_display_swap(MfbUcState *, uint32_t) noexcept;
bool frame_info_sample_locked(DisplayState &) noexcept;
void frame_info_swap(DisplayState &, const frameinfo::Swap *) noexcept;

DisplayState &mfb_display(const void *self) noexcept {
    return self == g_secondary.mfb_instance ? g_secondary : g_primary;
}

// Each output owns three HVS lists. A list always includes the desktop
// and can also reference a premultiplied BGRA cursor.
inline constexpr uint64_t kHvs6PhysBase = 0x107c580000ULL;
inline constexpr uint32_t kHvs6MmioSize = 0x1a000u;
inline constexpr uint32_t kHvs6DlistOff = 0x4000u;

// Three lists and one immutable filter per output (Pectin PR #14). Each list must hold
// two independently scaled planes plus the final list terminator. The firmware's own
// lists stay below 0x400 words.
constexpr unsigned kListBase = 0x600u;
constexpr unsigned kListWords = 0x30u;
constexpr unsigned kOutputWords = 0xa0u;
constexpr unsigned list_base(bool secondary) noexcept {
    return kListBase + (secondary ? kOutputWords : 0u);
}
constexpr unsigned filter_address(bool secondary) noexcept {
    return list_base(secondary) + cursor::banks * kListWords;
}
static_assert(2 * hvs::Plane::limit + 1 <= kListWords);
static_assert(filter_address(false) + hvs::filter_words <= list_base(true));
static_assert(filter_address(true) + hvs::filter_words <= 4096);
static_assert(cursor::banks == ring::kLists);

// The number (0..2) of one of this output's lists from its list address, or -1 for any other list.
constexpr int list_number(bool secondary, uint32_t address) noexcept {
    const uint32_t offset = address - list_base(secondary);
    return offset < ring::kLists * kListWords && offset % kListWords == 0u
               ? static_cast<int>(offset / kListWords)
               : -1;
}
static_assert(list_number(false, kListBase + kListWords) == 1 && list_number(true, kListBase) == -1);

MmioRegion g_hvs{};
bool g_hvs_d0 = false;
platform::UncachedDmaRegion g_kms_fb0{};
platform::UncachedDmaRegion g_kms_fb0_retired{};
platform::UncachedDmaRegion g_kms_fb1{};
platform::UncachedDmaRegion g_kms_fb1_retired{};

inline uint32_t hvs_ctrl0_reg(uint32_t ch) noexcept {
    return g_hvs_d0 ? (0x100u + ch * 0x40u) : (0x30u + ch * 0x20u);
}
inline uint32_t hvs_lptrs_reg(uint32_t ch) noexcept {
    return g_hvs_d0 ? (0x110u + ch * 0x40u) : (0x3cu + ch * 0x20u);
}
inline uint32_t hvs_status_reg(uint32_t ch) noexcept {
    return g_hvs_d0 ? (0x118u + ch * 0x40u) : (0x44u + ch * 0x20u);
}
inline uint32_t hvs_dl_reg(uint32_t ch) noexcept {
    return g_hvs_d0 ? (0x11cu + ch * 0x40u) : (0x48u + ch * 0x20u);
}

/* SCALER6_DISPX_STATUS: MODE (bits 14:13, 0 = disabled) and FRCNT (bits 21:16). */
inline bool hvs_status_disabled(uint32_t status) noexcept {
    return ((status >> 13) & 3u) == 0u;
}

/* Does the HVS6 actually run this channel's display pipeline? Display-list RAM may only be
 * written then. When the firmware finds no monitor at all ("hotplug 0" on both ports) it can
 * leave a channel enabled in CTRL0 while STATUS reads MODE=disabled with a frozen frame
 * counter. A store into display-list RAM in that state never completes (the CPU stalls in
 * the dsb after the store, with no abort). So: enabled, not disabled, and FRCNT must move
 * within ~3 frames at 24 Hz. Costs up to 120 ms, once per cursor setup. */
bool hvs_channel_live(uint32_t ch) noexcept {
    if (!g_hvs.valid() || ch >= 3u || (g_hvs.rd32(hvs_ctrl0_reg(ch)) & (1u << 31)) == 0u) return false;
    const uint32_t first = g_hvs.rd32(hvs_status_reg(ch));
    if (hvs_status_disabled(first)) return false;
    for (uint32_t i = 0; i < 12u; ++i) {
        kpi_IOSleep(10u);
        const uint32_t now = g_hvs.rd32(hvs_status_reg(ch));
        if (hvs_status_disabled(now)) return false;
        if (((now ^ first) >> 16) & 0x3fu) return true;
    }
    return false;
}

void upload_pointer(DisplayState &d) noexcept {
    d.pointer.upload(d.cursor_memory.as<volatile uint32_t>() +
                         d.cursor_storage.current * cursor::bank_bytes / sizeof(uint32_t),
                     d.fb.hdr_white);
}

void commit_planes_locked(DisplayState &d, bool upload = false) noexcept {
    if (!d.cursor_memory.valid()) return;
    if (!d.hvs_cursor_ready) { // no output here, but an add-on may show the pointer
        if (upload) upload_pointer(d);
        return;
    }
    // Do not write either the active list or the next list armed for vblank.
    const uint32_t lact = g_hvs.rd32(hvs_dl_reg(d.hvs_ch)) & 0xfffu;
    const uint32_t armed = g_hvs.rd32(hvs_lptrs_reg(d.hvs_ch)) & 0xfffu;
    const uint32_t slot_a = list_base(d.secondary);
    const unsigned list = ring::pick_list(list_number(d.secondary, lact), list_number(d.secondary, armed));
    const uint32_t slot = slot_a + list * kListWords;
    const uint32_t base = kHvs6DlistOff + slot * 4u;

    const unsigned filter = filter_address(d.secondary);
    // Underscan scales the desktop into a smaller target and moves it; the HVS paints the rest black.
    const Raster source = d.scan_layout.width ? d.scan_layout : Raster{d.fb.width, d.fb.height, d.fb.stride};
    const auto fit = underscan::layout(d.fb.width, d.fb.height, d.underscan, d.swap_destination, source);
    const auto &area = fit.desktop;
    const bool full = area.covers(d.fb.width, d.fb.height);
    const hvs::Desktop desktop(d.hvs_primary, full ? d.scan_layout : source, area.width, area.height, d.port,
                               filter);
    for (unsigned i = 0; i < desktop.size; ++i)
        g_hvs.wr32(base + 4 * i,
                   i == 1 ? underscan::shift_position(desktop.words[i], area.x, area.y) : desktop.words[i]);

    auto &storage = d.cursor_storage;
    if (upload) {
        storage.current = storage.available((lact - slot_a) / kListWords, (armed - slot_a) / kListWords);
        upload_pointer(d);
    }
    storage.images[(slot - slot_a) / kListWords] = storage.current;
    // The HVS scales the original bitmap; the plane keeps the sampling phase when clipped.
    const auto address = d.cursor_memory.phys + storage.current * cursor::bank_bytes;
    auto image = d.pointer;
    image.rect = underscan::cursor_rect(fit.outer, d.fb.width, d.fb.height, d.pointer.rect, d.pointer.width,
                                        d.pointer.height);
    const cursor::Plane pointer(image, d.fb.width, d.fb.height, address, d.hvs_primary[0], d.port, filter);
    const uint32_t overlay = base + 4 * desktop.size;
    for (unsigned i = 0; i < pointer.size; ++i)
        g_hvs.wr32(overlay + 4 * i, pointer.words[i]);
    g_hvs.wr32(overlay + 4 * pointer.size, hvs::end);
    // Asleep: the list ends before its first plane, and the HVS paints the whole picture black. The rest is
    // kept up to date all the same, so waking up shows the newest pointer.
    if (d.blanked) g_hvs.wr32(base, hvs::end);

    asm volatile("dsb sy" ::: "memory");
    /* SCALER6_DISPX_LPTRS is the writable dlist head pointer (bits 11:0);
     * SCALER6_DISPX_DL is the read-only hardware-latched LACT status! */
    g_hvs.wr32(hvs_lptrs_reg(d.hvs_ch), slot & 0xfffu);
    d.hvs_active_slot = slot;
    // Every list carries the newest desktop buffer, so a cursor-only list keeps that buffer busy too.
    d.flips.wrote(list, d.flips.armed);
    d.list_frcnt = (g_hvs.rd32(hvs_status_reg(d.hvs_ch)) >> 16) & 0x3fu;
}

// Each output owns its filter. It has to be there before the first list that can reference it;
// cursor swaps can precede publication of the second display. Only on a running output, as the lists.
void load_filter(const DisplayState &d) noexcept {
    for (unsigned i = 0; i < hvs::filter_words; ++i)
        g_hvs.wr32(kHvs6DlistOff + 4 * (filter_address(d.secondary) + i), hvs::coefficient_word(i));
}

/* Runs at boot and again after every hot-plug framebuffer change (the HVS6 is mapped and the
 * cursor buffer allocated only once). */
void hvs_cursor_init(DisplayState &d) noexcept {
    if (d.hvs_cursor_ready || d.fb.phys_addr == 0ULL || d.fb.width == 0u || d.fb.height == 0u) return;
    if (!g_hvs.valid() && !g_hvs.map(kHvs6PhysBase, kHvs6MmioSize)) return;
    const uint32_t ver = g_hvs.rd32(0x00u);
    const uint32_t ver_id = ver & 0xFFu;
    klog("[malum:hvs] SCALER6_VERSION=0x%08x (id=0x%02x %s)\n", ver, ver_id,
         (ver_id == 0x53u) ? "C0" : ((ver_id == 0x54u) ? "D0" : "unk"));
    if (g_prov_instance && !d.secondary) {
        auto *prov = static_cast<IOService *>(g_prov_instance);
        kpi_IORegistryEntry_setPropU64(prov, "MalumHvsVer", ver, 32u);
        kpi_IORegistryEntry_setPropU64(prov, "MalumHvsFbPa", d.fb.phys_addr, 64u);
    }
    if (ver_id != 0x53u && ver_id != 0x54u) {
        if (g_prov_instance)
            kpi_IORegistryEntry_setPropU64(static_cast<IOService *>(g_prov_instance), "MalumHvsFail", 1u,
                                           32u);
        return; /* Only BCM2712 C0 (0x53) and D0 (0x54) layouts are supported */
    }
    g_hvs_d0 = (ver_id == 0x54u);

    // Both allocations live with the output, including across mode changes, and are kept without a
    // running output too: an add-on may show the pointer.
    const bool again = d.cursor_memory.valid();
    if (!again) {
        auto *pixels = static_cast<uint32_t *>(kpi_IOMallocData(cursor::source_bytes));
        if (!pixels) return;
        if (!d.cursor_memory.alloc_scanout(cursor::banks * cursor::bank_bytes, kHostPageSize)) {
            kpi_IOFreeData(pixels, cursor::source_bytes);
            klog("[malum:hvs] Cannot allocate cursor buffers\n");
            return;
        }
        mem_zero(pixels, cursor::source_bytes);
        d.pointer.pixels = pixels;
    }

    // cmdline.txt can be edited on any computer, so it overrides the packed boot-args.
    const char *underscan_arg = d.secondary ? "malum_underscan1" : "malum_underscan";
    d.underscan = {};
    const char *const sources[] = {kpi_PE_boot_args(), bootdev::firmware_cmdline()};
    for (const char *args : sources) {
        if (underscan::from_boot_args(args, underscan_arg, d.underscan) == underscan::Arg::Invalid)
            klog("[malum:hvs] %s ignored: use a percent (2.5), h,v or l,t,r,b pixels\n", underscan_arg);
    }
    if (!d.secondary) {
        unsigned off = 0u;
        for (const char *args : sources)
            if (const unsigned n = ring::digit_arg(args, "malum_display_off=", '1', '7')) off = n;
        g_display_off = static_cast<uint8_t>(off);
        if (off) klog("[malum:disp] malum_display_off=%u\n", off);
    }

    const uint32_t fb_lo = static_cast<uint32_t>(d.fb.phys_addr & 0xFFFFFFFFu);
    bool found = false;
    uint32_t last_w6[3]{0u, 0u, 0u};
    for (uint32_t attempt = 0; attempt < 5u && !found; ++attempt) {
        if (attempt > 0u) kpi_IOSleep(20u); /* wait for next VSYNC after mailbox FB switch */
        for (uint32_t ch = 0; ch < 3u && !found; ++ch) {
            const uint32_t ctrl0 = g_hvs.rd32(hvs_ctrl0_reg(ch));
            const uint32_t stat = g_hvs.rd32(hvs_status_reg(ch));
            const uint32_t lptrs = g_hvs.rd32(hvs_lptrs_reg(ch)) & 0xFFFu;
            const uint32_t lact = g_hvs.rd32(hvs_dl_reg(ch));
            if (attempt == 0u)
                klog("[malum:hvs] C0 ch%u: ctrl0=0x%08x stat=0x%08x dl=0x%08x lptrs=0x%x\n", ch, ctrl0, stat,
                     lact, lptrs);
            if ((ctrl0 & (1u << 31)) == 0u) continue;
            const uint32_t heads[2]{lact, lptrs};
            for (uint32_t h = 0; h < 2u && !found; ++h) {
                const uint32_t dl = heads[h];
                if (dl >= 0x1000u || (h == 1u && dl == lact)) continue;
                uint32_t w[8];
                for (uint32_t i = 0; i < 8u; ++i) {
                    w[i] = g_hvs.rd32(kHvs6DlistOff + (dl + i) * 4u);
                }
                last_w6[ch] = w[6];
                const bool match_fb = (w[6] == fb_lo || (w[6] & 0x3FFFFFFFu) == (fb_lo & 0x3FFFFFFFu));
                const bool match_s1 = w[6] != 0u && driver_scan_buffer(d, w[6]);
                if ((w[0] & (1u << 30)) != 0u && (match_fb || match_s1)) {
                    d.hvs_ch = ch;
                    d.hvs_orig_dl = dl;
                    d.scan_layout = {};
                    for (uint32_t i = 0; i < 8u; ++i)
                        d.hvs_primary[i] = w[i];
                    if (match_s1 && !match_fb) {
                        /* HVS6 was still scanning one of our scanout buffers after a no-op hotplug alloc:
                         * restore primary plane address to buffer 0 (d.fb.phys_addr). */
                        d.hvs_primary[5] = (d.hvs_primary[5] & ~0xffu) |
                                           static_cast<uint32_t>((d.fb.phys_addr >> 32) & 0xffu);
                        d.hvs_primary[6] = fb_lo;
                    }
                    found = true;
                }
            }
        }
    }
    if (!found) {
        if (g_prov_instance) {
            auto *prov = static_cast<IOService *>(g_prov_instance);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsFail", 2u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsCursorReady", 0u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsCh0W6", last_w6[0], 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsCh1W6", last_w6[1], 32u);
        }
        klog("[malum:hvs] No active C0 channel matched FB pa=0x%llx; HW cursor disabled\n",
             static_cast<unsigned long long>(d.fb.phys_addr));
        return;
    }
    // Every write below goes to display-list RAM. Never touch it on a stopped pipeline.
    if (!hvs_channel_live(d.hvs_ch)) {
        if (g_prov_instance)
            kpi_IORegistryEntry_setPropU64(static_cast<IOService *>(g_prov_instance), "MalumHvsFail", 3u,
                                           32u);
        klog("[malum:hvs] ch%u is not scanning out (status=0x%08x): no HVS lists, HW cursor disabled\n",
             d.hvs_ch, g_hvs.rd32(hvs_status_reg(d.hvs_ch)));
        return;
    }
    load_filter(d);
    if (again) {
        /* hot-plug re-init: same cursor buffer and image, new channel / primary plane */
        if (d.fb_lock) kpi_IOLockLock(d.fb_lock);
        d.hvs_cursor_ready = true;
        commit_planes_locked(d);
        if (d.fb_lock) kpi_IOLockUnlock(d.fb_lock);
        if (g_prov_instance) {
            auto *prov = static_cast<IOService *>(g_prov_instance);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsFail", 0u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsCursorReady", 1u, 32u);
        }
        klog("[malum:hvs] HW Cursor ONLINE again: ch%u orig_dl=0x%x primary w6=0x%08x\n", d.hvs_ch,
             d.hvs_orig_dl, d.hvs_primary[6]);
        return;
    }

    if (d.fb_lock) kpi_IOLockLock(d.fb_lock);
    d.hvs_cursor_ready = true;
    commit_planes_locked(d);
    if (d.fb_lock) kpi_IOLockUnlock(d.fb_lock);
    if (g_prov_instance) {
        auto *prov = static_cast<IOService *>(g_prov_instance);
        if (!d.secondary) {
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsFail", 0u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsCursorReady", 1u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsCh0Ctrl", g_hvs.rd32(hvs_ctrl0_reg(d.hvs_ch)), 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsPriW1", d.hvs_primary[1], 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsPriW3", d.hvs_primary[3], 32u);
        } else {
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsSecCursorReady", 1u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsSecFbPa", d.fb.phys_addr, 64u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsSecCtrl", g_hvs.rd32(hvs_ctrl0_reg(d.hvs_ch)), 32u);
        }
    }

    kpi_IOSleep(25u); /* Wait >1 VSYNC (16.7ms @ 60Hz) to verify HVS6 latched new dlist */
    const uint32_t lptrs = g_hvs.rd32(hvs_lptrs_reg(d.hvs_ch));
    const uint32_t lact = g_hvs.rd32(hvs_dl_reg(d.hvs_ch));
    const uint32_t w4_pri = g_hvs.rd32(kHvs6DlistOff + (d.hvs_active_slot + 4u) * 4u);
    const uint32_t w13_cur = g_hvs.rd32(kHvs6DlistOff + (d.hvs_active_slot + 13u) * 4u);
    const uint32_t ubm_sz = g_hvs.rd32(0x0cu);
    const uint32_t bad_upm = g_hvs.rd32(0x22cu);
    const uint32_t bad_axi = g_hvs.rd32(0x230u);
    klog("[malum:hvs] HW Cursor ONLINE: ch%u orig_dl=0x%x "
         "post-vsync lptrs=0x%x dl_lact=0x%x w4=0x%08x w13=0x%08x ubm=0x%x bad_upm=0x%x bad_axi=0x%x\n",
         d.hvs_ch, d.hvs_orig_dl, lptrs, lact, w4_pri, w13_cur, ubm_sz, bad_upm, bad_axi);
}

/* IOMobileFramebuffer + UserClient state (with intermediate AppleCLCD2 for SPDisplaysReporter) */
CustomMetaClass g_clcd2_meta{};
CustomMetaClass g_mfb_meta{};
CustomMetaClass g_mfb_uc_meta{};
// WindowServer requires the IOMobileFramebuffer prefix when opening the client.
constexpr char kFramebufferClientName[] = "IOMobileFramebufferMalumUserClient";
uint64_t *g_mfb_vptr = nullptr;
uint64_t *g_mfb_uc_vptr = nullptr;
using DtorFn = void (*)(void *);
DtorFn g_mfb_uc_base_dtor = nullptr;
IOSurfaceRoot *g_surface_root = nullptr;

struct MfbUcState {
    DisplayState *display;
    task_t owner;
    IOLock *lock;
    bool closed;
    bool powered;
    SwapReceipts swaps;
    uint32_t background;
    uint32_t last_surface_id[4];
    uint32_t block_log_count;
    uint64_t begun_us; /* when the open swap's SwapBegin came in, before it had the lock */
    hotplug::KnownState known;
};

inline constexpr uint32_t kUcStateOffset = 0x180u;
static_assert(kUcStateOffset + sizeof(MfbUcState) <= kUcInstanceSize, "MfbUcState outgrew the instance");

inline MfbUcState *uc_state(void *self) noexcept {
    return reinterpret_cast<MfbUcState *>(static_cast<uint8_t *>(self) + kUcStateOffset);
}
inline const void *uc_of(const MfbUcState *st) noexcept {
    return reinterpret_cast<const uint8_t *>(st) - kUcStateOffset;
}

/* Notification ports and hot-plug callouts of the IOMobileFramebuffer user clients
 * (display_hotplug.hpp). Lock order: a client's st->lock, then g_notify_lock. */
hotplug::NotifyTable<void> g_notify{};
IOLock *g_notify_lock = nullptr;
uint32_t g_notify_logs = 0u;

/* The frame info thread, see frame_info_sample_locked(). */
IOLock *g_info_lock = nullptr;
bool g_info_on = false;
bool g_info_kick = false;
NoticeStats g_notices{}; /* written by the frame info thread only */

void release_port(void *port) noexcept {
    kpi_ipc_port_release_send(port);
}

/* Drops every port `uc` registered (client closed or freed). */
void notify_forget(void *uc) noexcept {
    if (!g_notify_lock) return;
    void *drop[hotplug::kNotifyTypes]{};
    uint32_t n = 0u;
    kpi_IOLockLock(g_notify_lock);
    g_notify.remove(uc, [&](void *p) {
        if (n < hotplug::kNotifyTypes) drop[n++] = p;
    });
    kpi_IOLockUnlock(g_notify_lock);
    for (uint32_t i = 0; i < n; ++i)
        release_port(drop[i]);
}

/* IOUserClient::registerNotificationPort(ipc_port *, uint32 type, uint32 refcon), called by
 * IOConnectSetNotificationPort. IOMobileFramebuffer.framework registers one port per
 * notification type it listens to. Accepted ports belong to the table until replaced or the
 * client goes away; a refused port is released by MIG. */
IOReturn mfb_uc_registerNotificationPort(void *self, void *port, uint32_t type, uint32_t) noexcept {
    auto *st = uc_state(self);
    if (!st->lock) return kIOReturnNotOpen;
    if (!g_notify_lock) return kIOReturnNotReady;
    void *old = nullptr;
    /* Same order as SetNotify (st->lock, then g_notify_lock). Once clientClose or the destructor
     * has marked the client closed and dropped its ports, nothing can be registered again. */
    kpi_IOLockLock(st->lock);
    kpi_IOLockLock(g_notify_lock);
    const IOReturn rc =
        g_notify.register_port_if_open(st->closed, self, type, port, [&](void *p) { old = p; });
    const bool log = g_notify_logs < 24u;
    if (log) ++g_notify_logs;
    kpi_IOLockUnlock(g_notify_lock);
    kpi_IOLockUnlock(st->lock);
    if (old) release_port(old);
    if (log) {
        klog("[malum:hotplug] IOMFB client 0x%llx: notification port type %u %s (rc=0x%x)\n",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self) & 0xffffu), type,
             port ? "registered" : "cleared", static_cast<uint32_t>(rc));
    }
    return rc;
}

void frame_info_start() noexcept;
void resend_hotplug_locked() noexcept;

/* External method 72 SetNotify {callback, refcon, type, tag mask} (IOMobileFramebufferUserClient::
 * s_set_notify in 26B131). Runs in the client's task, which setAsyncReference64 needs. */
IOReturn mfb_uc_set_notify(void *self, task_t task, uint64_t callback, uint64_t refcon,
                           uint32_t type) noexcept {
    if (!g_notify_lock) return kIOReturnNotReady;
    kpi_IOLockLock(g_notify_lock);
    const IOReturn rc = g_notify.set_notify(
        self, callback, refcon, type,
        [&](void *port, uint64_t cb, uint64_t rf, uint64_t ref[8]) {
            kpi_IOUserClient_setAsyncReference64(ref, port, cb, rf, task);
        },
        uc_state(self)->display->secondary);
    const bool info = type == hotplug::kNotifyFrameInfo;
    const bool log = (type == hotplug::kNotifyHotPlug || info) && g_notify_logs < 24u;
    if (log) ++g_notify_logs;
    if (type == hotplug::kNotifyHotPlug) resend_hotplug_locked();
    kpi_IOLockUnlock(g_notify_lock);
    if (log) {
        klog("[malum:hotplug] IOMFB client 0x%llx, display %u: %s callout %s (rc=0x%x)\n",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self) & 0xffffu),
             uc_state(self)->display->secondary ? 1u : 0u, info ? "frame info" : "hot-plug",
             callback ? "armed" : "removed", static_cast<uint32_t>(rc));
    }
    if (info && callback && rc == kIOReturnSuccess) frame_info_start();
    return rc;
}

/* Delivers a hot-plug state change the way IOMobileFramebufferLegacy::hotPlug_notify does:
 * async result kIOReturnSuccess with two 32-bit arguments (state low, high), may be dropped if
 * the client's queue is full (kIOUserNotifyOptionCanDrop). QuartzCore's
 * IOMFBServer::hotplug_callback then re-reads the display modes. */
IOReturn tell_hotplug(hotplug::NotifyClient<void> &e, uint64_t state) noexcept {
    uint64_t a[2] = {state & 0xffffffffULL, state >> 32};
    auto &known = uc_state(const_cast<void *>(e.uc))->known;
    known.learned(state);
    const IOReturn r = kpi_IOUserClient_sendAsyncResult64WithOptions(e.hotplug_ref, kIOReturnSuccess, a, 2u,
                                                                     1u /* kIOUserNotifyOptionCanDrop */);
    if (r != kIOReturnSuccess) known.dropped();
    return r;
}

/* Tells the armed clients that missed the last change. Called when a callout is armed and on
 * every round of the monitor watch. */
void resend_hotplug_locked() noexcept {
    static uint32_t logs = 0u; /* g_notify_lock */
    (void)g_notify.for_each_hotplug([](hotplug::NotifyClient<void> &e) {
        const auto *st = uc_state(const_cast<void *>(e.uc));
        const uint64_t state = __atomic_load_n(&st->display->digital_out_state, __ATOMIC_ACQUIRE);
        if (!st->known.outdated(state)) return;
        const IOReturn r = tell_hotplug(e, state);
        if (logs >= 16u) return;
        ++logs;
        klog("[malum:hotplug] IOMFB client 0x%llx, display %u missed state %llu: sent again (rc=0x%x)\n",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(e.uc) & 0xffffu),
             st->display->secondary ? 1u : 0u, static_cast<unsigned long long>(state),
             static_cast<uint32_t>(r));
    });
}

void send_hotplug(DisplayState &d, uint64_t state) noexcept {
    if (!g_notify_lock) return;
    uint32_t failed = 0u;
    IOReturn last_err = kIOReturnSuccess;
    kpi_IOLockLock(g_notify_lock);
    uint32_t sent = 0;
    (void)g_notify.for_each_hotplug([&](hotplug::NotifyClient<void> &e) {
        if (uc_state(const_cast<void *>(e.uc))->display != &d) return;
        ++sent;
        const IOReturn r = tell_hotplug(e, state);
        if (r != kIOReturnSuccess) {
            ++failed;
            last_err = r;
        }
    });
    kpi_IOLockUnlock(g_notify_lock);
    klog("[malum:hotplug] hot-plug state %llu sent to %u IOMobileFramebuffer client(s), %u failed (last "
         "0x%x)\n",
         static_cast<unsigned long long>(state), sent, failed, static_cast<uint32_t>(last_err));
}

const OSMetaClass *prov_getMetaClass(const void *) noexcept {
    return g_prov_meta.as_meta();
}
const OSMetaClass *mfb_getMetaClass(const void *) noexcept {
    return g_mfb_meta.as_meta();
}
const OSMetaClass *mfb_uc_getMetaClass(const void *) noexcept {
    return g_mfb_uc_meta.as_meta();
}
uint32_t mfb_display_width(const void *self) noexcept {
    return mfb_display(self).logical_w ? mfb_display(self).logical_w : mfb_display(self).fb.width;
}
uint32_t mfb_display_height(const void *self) noexcept {
    return mfb_display(self).logical_h ? mfb_display(self).logical_h : mfb_display(self).fb.height;
}
void mfb_get_display_size(const void *self, uint32_t *w, uint32_t *h) noexcept {
    if (w) *w = mfb_display(self).logical_w ? mfb_display(self).logical_w : mfb_display(self).fb.width;
    if (h) *h = mfb_display(self).logical_h ? mfb_display(self).logical_h : mfb_display(self).fb.height;
}

uint32_t compute_dpi_u32(DisplayState &d) noexcept {
    const uint32_t w = d.logical_w ? d.logical_w : d.fb.width;
    if (d.has_edid && d.edid_mode.width_cm > 0u) {
        const uint32_t dpi = (w * 254u) / (d.edid_mode.width_cm * 100u);
        if (dpi >= 48u && dpi <= 320u) return dpi;
    }
    return 96u;
}

/* Pure-integer IEEE-754 binary32 encoder (-mgeneral-regs-only safe, no FP regs). */
uint32_t u32_to_f32_bits(uint32_t v) noexcept {
    if (v == 0u) return 0u;
    uint32_t msb = 31u;
    while (msb > 0u && ((v >> msb) & 1u) == 0u)
        --msb;
    const uint32_t exp = msb + 127u;
    uint32_t mant = (msb > 23u) ? (v >> (msb - 23u)) : (v << (23u - msb));
    return (exp << 23) | (mant & 0x7FFFFFu);
}

void dict_set_str(OSObject *d, const char *key, const char *val) noexcept {
    if (!d || !key || !val) return;
    if (OSObject *s = kpi_OSString_withCString(val)) {
        kpi_OSDictionary_setObject(d, key, s);
        kpi_OSObject_release(s);
    }
}

void dict_set_u32(OSObject *d, const char *key, uint32_t val) noexcept {
    if (!d || !key) return;
    if (OSObject *n = kpi_OSNumber_withNumber(val, 32u)) {
        kpi_OSDictionary_setObject(d, key, n);
        kpi_OSObject_release(n);
    }
}

void dict_set_bool(OSObject *d, const char *key, bool val) noexcept {
    if (!d || !key) return;
    /* OSBoolean::withBoolean returns singleton kOSBooleanTrue/False (do not release). */
    if (OSObject *b = kpi_OSBoolean_withBoolean(val)) {
        kpi_OSDictionary_setObject(d, key, b);
    }
}

void dict_set_subdict(OSObject *d, const char *key, OSObject *sub) noexcept {
    if (!d || !key || !sub) return;
    kpi_OSDictionary_setObject(d, key, reinterpret_cast<const OSObject *>(sub));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(sub));
}

OSObject *make_color_point_dict(uint32_t x16, uint32_t y16, uint32_t gamma16) noexcept {
    OSObject *pt = kpi_OSDictionary_withCapacity(3u);
    if (!pt) return nullptr;
    dict_set_u32(pt, "X", x16);
    dict_set_u32(pt, "Y", y16);
    dict_set_u32(pt, "Gamma", gamma16);
    return pt;
}

void add_display_mode(DisplayState &d, uint32_t w, uint32_t h, uint32_t refresh_mhz, bool preferred,
                      const mbox::EdidTiming *dtd = nullptr) noexcept {
    if (w < 640u || w > 4096u || h < 480u || h > 2160u) return;
    if (refresh_mhz < 23000u || refresh_mhz > 240000u) refresh_mhz = 60000u;
    for (uint32_t i = 0; i < d.mode_count; ++i) {
        const uint32_t diff = (d.modes[i].refresh_mhz > refresh_mhz) ? (d.modes[i].refresh_mhz - refresh_mhz)
                                                                     : (refresh_mhz - d.modes[i].refresh_mhz);
        if (d.modes[i].width == w && d.modes[i].height == h && diff < 300u) return;
    }
    if (d.mode_count >= kMaxModes) return;
    DisplayModeEntry e{};
    e.timing_id = d.timing_id_base + d.mode_count;
    e.width = w;
    e.height = h;
    e.refresh_mhz = refresh_mhz;
    e.preferred = preferred;
    if (dtd && (dtd->flags & mbox::kEdidFlagHasDtd)) {
        e.h_blank = dtd->h_blank;
        e.h_fp = dtd->h_fp;
        e.h_sw = dtd->h_sw;
        e.v_blank = dtd->v_blank;
        e.v_fp = dtd->v_fp;
        e.v_sw = dtd->v_sw;
        e.pclk_hz = dtd->pclk_hz;
        e.flags = dtd->flags;
        e.vic = dtd->vic;
    }
    d.modes[d.mode_count++] = e;
}

[[gnu::cold, clang::minsize]] void build_display_mode_table(DisplayState &d) noexcept {
    d.mode_count = 0u;
    const mbox::EdidTiming *pref_dtd = nullptr;
    uint32_t pref_hz = 60000u;
    if (d.has_edid) {
        if (d.edid_mode.width == d.fb.width && d.edid_mode.height == d.fb.height &&
            d.edid_mode.refresh_mhz >= 23000u) {
            pref_hz = d.edid_mode.refresh_mhz;
        }
        for (uint32_t i = 0; i < d.edid_mode.timing_count; ++i) {
            const auto &t = d.edid_mode.timings[i];
            if (t.width == d.fb.width && t.height == d.fb.height) {
                pref_dtd = &t;
                if (t.refresh_mhz >= 23000u) pref_hz = t.refresh_mhz;
                break;
            }
        }
    }
    /* Index 0 (ID timing_id_base) is always the active native/boot resolution. */
    add_display_mode(d, d.fb.width, d.fb.height, pref_hz, true, pref_dtd);
    if (d.fixed_timing || d.offscreen) {
        d.active_timing_id = d.timing_id_base;
        d.active_color_id = kColorIdBase;
        d.logical_w = d.fb.width;
        d.logical_h = d.fb.height;
        return;
    }
    /* Add all real EDID timings (resolutions + refresh rates) reported by the monitor. */
    if (d.has_edid && d.edid_mode.timing_count > 0u) {
        for (uint32_t i = 0; i < d.edid_mode.timing_count; ++i) {
            const auto &t = d.edid_mode.timings[i];
            add_display_mode(d, t.width, t.height, t.refresh_mhz, false, &t);
        }
    } else {
        /* Headless fallback modes only when no EDID is available. */
        static constexpr struct {
            uint32_t w, h;
        } kFallbackModes[] = {
            {1920u, 1080u},
            {1600u, 900u},
            {1280u, 720u},
            {1024u, 768u},
        };
        for (const auto &m : kFallbackModes) {
            if (m.w <= d.fb.width && m.h <= d.fb.height) {
                add_display_mode(d, m.w, m.h, 60000u, false);
            }
        }
    }
    d.active_timing_id = d.timing_id_base;
    d.active_color_id = d.fb.hdr_white ? kColorIdHdr : kColorIdBase;
    d.logical_w = d.fb.width;
    d.logical_h = d.fb.height;
}

/* `peak` 0: SDR. */
void set_hdr(mbox::EdidTiming &t, uint8_t peak) noexcept {
    t.hdr_peak = peak;
    t.ten_bits = peak && g_hdr_ten_bits;
}

/* How bright a display that shows HDR gets, as an EDID code. 0: it does not, or not at this pixel clock.
 * Strictly gated on EDID CTA-861 HDR Static Metadata + BT.2020 + 10-bit Deep Color + HDMI link budget.
 * Ported from Pectin (8faf196d, MIT). */
uint8_t hdr_peak(const mbox::EdidMode &mode, uint32_t pclk_hz) noexcept {
    if (!g_hdr || !mode.is_hdmi || !mode.hdr.ready() || !pclk_hz) return 0u;
    mbox::EdidTiming t{};
    t.pclk_hz = pclk_hz;
    set_hdr(t, mode.hdr.peak ? mode.hdr.peak : hdr::usual_peak);
    const uint32_t link = t.link_hz();
    if (link > 600000000u) return 0u;
    if (link > 340000000u && !mode.scdc_supported) return 0u;
    if (mode.max_tmds_mhz && link > static_cast<uint64_t>(mode.max_tmds_mhz) * 1000000ULL) return 0u;
    return t.hdr_peak;
}

/* macOS sets how bright SDR content is on an HDR display: with a swap, or with this parameter in 1 / 65536 of
 * 100 nits. It says so only once, so the value is kept for when HDR comes on. */
inline constexpr uint64_t kParameterUiScale = 6u;
void set_hdr_white(DisplayState &d, uint64_t nits) noexcept {
    if (!d.fb_lock || !nits || nits > 10000u) return;
    kpi_IOLockLock(d.fb_lock);
    d.hdr_white = static_cast<uint32_t>(nits);
    if (d.fb.hdr_white && d.fb.hdr_white != d.hdr_white) {
        d.fb.hdr_white = d.hdr_white;
        commit_planes_locked(d, true);
    }
    kpi_IOLockUnlock(d.fb_lock);
}

/* Tell the HDMI audio driver which monitor is live on a connector. */
void audio_sink_ready(uint32_t port, const uint8_t *edid, uint32_t len) noexcept {
    if (g_hvs.valid()) malum::hdmi_audio::sink_ready(port, edid, len, g_hvs.rd32(0) & 0xffu);
}

bool parse_boot_res_arg(uint32_t &out_w, uint32_t &out_h) noexcept {
    char buf[32]{};
    if (!kpi_PE_parse_boot_argn("pi5_res", buf, static_cast<int>(sizeof(buf) - 1u))) return false;
    return hotplug::parse_resolution_arg(buf, out_w, out_h);
}

bool alloc_vc_fb_safe(uint32_t w, uint32_t h, mbox::FramebufferInfo &fbi) noexcept {
    /* Allocate single-buffered VideoCore FB so higher resolutions (e.g. 2560x1080 = 10.55 MiB,
     * 2560x1440 = 14.06 MiB) fit inside VideoCore's <16 MiB legacy FB heap and HVS6 two-buffer
     * direct scanout remains active (buffer 1 lives in XNU DRAM). */
    if (!mbox::alloc_framebuffer(w, h, 32u, fbi, false)) return false;
    /* Reject silent firmware fallback (e.g. 640x480 when requesting ultrawide 2560x1080)
     * and guard against any VideoCore FB colliding with EL2 stub @ 0x40080000. */
    if (fbi.width != w || fbi.height != h) return false;
    if (fbi.phys_addr == 0ULL || fbi.size == 0u || (fbi.phys_addr + fbi.size) > 0x40000000ULL) {
        return false;
    }
    return true;
}

// Read the live console only while the firmware still owns the primary.
bool prepare_boot_frame(const DisplayState &d, scanout::Canvas target) noexcept {
    const auto &fb = d.fb;
    const uint64_t bytes = static_cast<uint64_t>(fb.stride) * fb.height;
    if (!d.fb_md || !fb.phys_addr || fb.phys_addr >= kFirmwareLimit || bytes > fb.size ||
        bytes > kFirmwareLimit - fb.phys_addr)
        return false;
    auto *map = kpi_IOMemoryDescriptor_map(d.fb_md, 0u);
    if (!map) return false;
    const auto *pixels = reinterpret_cast<const uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(map));
    const bool copied = copy_boot_frame({pixels, fb.width, fb.height, fb.stride, bytes}, target);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
    return copied;
}

/* macOS can choose a mode while the monitor watch is switching the same display. Each then waits for
 * the other. A mode ID of the old monitor is not found any more afterwards. Taken after a client's
 * st->lock or g_dual_lock and before present_lock, fb_lock and g_notify_lock.
 * The fault is one that Pectin (github.com/Cosmo/pectin, d5d3d779) by Cosmo guards against. */
struct ModeGuard {
    IOLock *lock;
    explicit ModeGuard(DisplayState &d) noexcept : lock(d.mode_lock) {
        if (lock) kpi_IOLockLock(lock);
    }
    ~ModeGuard() {
        if (lock) kpi_IOLockUnlock(lock);
    }
    ModeGuard(const ModeGuard &) = delete;
    ModeGuard &operator=(const ModeGuard &) = delete;
};

enum class ModeChange { Runtime, Boot, AdoptStage1 };

// A reused framebuffer is blanked once the new mode is accepted, right before the old output stops: a
// refused request leaves the picture alone.
struct BlankFrame {
    void *pixels;
    size_t bytes;
};
void blank_frame(void *arg) noexcept {
    const auto &frame = *static_cast<const BlankFrame *>(arg);
    if (!frame.pixels) return;
    mem_zero(frame.pixels, frame.bytes);
    cpu_cache_clean_inv(frame.pixels, frame.bytes);
}

/* Before a mode change: hands out no buffer any more and waits for the GPU to finish the one it draws.
 * Gives present_lock up while it waits. The caller clears direct_closed. */
void direct_close_locked(DisplayState &d) noexcept {
    constexpr uint64_t kHandoverUs = 100000ULL; // a driver that died never hands its picture over
    d.direct_closed = true;
    while (d.direct_state == 1u && now_usec() - d.direct_time < kHandoverUs) {
        kpi_IOLockUnlock(d.present_lock);
        kpi_IOSleep(1u);
        kpi_IOLockLock(d.present_lock);
    }
    const uint64_t drawing = d.direct_state ? d.direct_seq : 0ULL;
    if (!drawing) return;
    kpi_IOLockUnlock(d.present_lock); // the job's completion takes it
    v3d::QueueStatus st;
    (void)v3d::wait_seqno(drawing, 1000000ULL, st);
    kpi_IOLockLock(d.present_lock);
}

/* Native BCM2712 HDMI0/HDMI1 KMS mode switch: allocates/reuses a contiguous XNU DRAM
 * framebuffer (supporting up to 4K 3840x2160 / 4096x2160 without VideoCore's 16 MiB FB cap),
 * reprograms PHY/PLL/SCDC/PV/HVS6 directly, re-arms the hardware cursor & two-buffer scanout,
 * and bumps fb_phys_gen so WindowServer seamlessly re-maps the new scanout geometry. */
bool kms_apply_mode(DisplayState &d, const mbox::EdidTiming &requested,
                    ModeChange change = ModeChange::Runtime) noexcept {
    const bool is_boot = change != ModeChange::Runtime;
    if (!hdmi_kms::is_supported()) return false;
    auto timing = requested;
    set_hdr(timing, timing.hdr_peak && d.has_edid ? hdr_peak(d.edid_mode, timing.pclk_hz) : 0u);
    if (timing.width < 640u || timing.width > 4096u || timing.height < 480u || timing.height > 2160u ||
        timing.pclk_hz < 25000000u || timing.link_hz() > 600000000u) {
        return false;
    }
    const uint32_t stride = (timing.width * 4u + 63u) & ~63u;
    const uint32_t frame_bytes = stride * timing.height;
    if (frame_bytes == 0u || frame_bytes > (36u * 1024u * 1024u)) return false;

    platform::UncachedDmaRegion &kms_fb = d.secondary ? g_kms_fb1 : g_kms_fb0;
    platform::UncachedDmaRegion &kms_fb_retired = d.secondary ? g_kms_fb1_retired : g_kms_fb0_retired;
    platform::UncachedDmaRegion next_fb{};
    bool allocated_new = false;
    uint64_t target_pa = 0ULL;
    uintptr_t target_va = 0u;
    size_t target_size = 0u;
    IOBufferMemoryDescriptor *target_desc = nullptr;
    BlankFrame blank{};

    if (kms_fb.valid() && kms_fb.size_bytes >= frame_bytes) {
        target_pa = kms_fb.phys;
        target_va = kms_fb.uncached_va;
        target_size = kms_fb.size_bytes;
        target_desc = kms_fb.desc;
        // The old picture has another row length and would show as noise at the new size. The one from
        // before the first monitor may be the boot text.
        if (!is_boot && (d.offscreen || timing.width != d.fb.width || timing.height != d.fb.height ||
                         (d.fb.hdr_white != 0u) != (timing.hdr_peak != 0u)))
            blank = {kpi_IOBufferMemoryDescriptor_getBytesNoCopy(kms_fb.desc), frame_bytes};
    } else {
        if (!next_fb.alloc_scanout(frame_bytes, 65536u)) {
            klog("[malum:kms] DRAM fb%u alloc (%u bytes for %ux%u) failed\n", d.secondary ? 1u : 0u,
                 frame_bytes, timing.width, timing.height);
            return false;
        }
        allocated_new = true;
        target_pa = next_fb.phys;
        target_va = next_fb.uncached_va;
        target_size = next_fb.size_bytes;
        target_desc = next_fb.desc;
    }

    // Both preallocated and on-demand DMA regions start black. Finish painting
    // before set_mode disables the old output and arms the new HVS list.
    if (change == ModeChange::AdoptStage1) {
        auto *pixels = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(target_desc));
        const bool copied = pixels && prepare_boot_frame(d, {pixels, timing.width, timing.height, stride});
        if (copied) cpu_cache_clean_inv(pixels, frame_bytes);
        klog("[malum:disp] boot frame %ux%u -> %ux%u copied=%u\n", d.fb.width, d.fb.height, timing.width,
             timing.height, copied ? 1u : 0u);
    }

    if (!is_boot) malum::hdmi_audio::invalidate_link(d.port);

    if (d.present_lock) {
        kpi_IOLockLock(d.present_lock);
        // The GPU may still draw the old size into this buffer.
        if (!is_boot) direct_close_locked(d);
    }
    bool cursor_was_ready = false;
    if (d.fb_lock) {
        kpi_IOLockLock(d.fb_lock);
        cursor_was_ready = d.hvs_cursor_ready;
        d.hvs_cursor_ready = false;
        d.scan_stats.settle();
        d.scan_pending = false;
        d.flips.armed = 0u;
        d.scan_broken = true;
        kpi_IOLockUnlock(d.fb_lock);
    }

    const uint32_t dlist_slot = list_base(d.secondary);
    const bool is_hdmi = !d.has_edid || d.edid_mode.is_hdmi;
    const bool scdc_ok = d.has_edid && d.edid_mode.scdc_supported;
    hdmi_kms::ModeSetResult res{};
    if (!hdmi_kms::set_mode(d.port, timing, target_pa, stride, dlist_slot, is_hdmi, scdc_ok, res, blank_frame,
                            &blank)) {
        if (allocated_new) next_fb.release();
        if (d.fb_lock) {
            kpi_IOLockLock(d.fb_lock);
            d.hvs_cursor_ready = cursor_was_ready;
            d.scan_broken = false;
            kpi_IOLockUnlock(d.fb_lock);
        }
        d.direct_closed = false;
        if (d.present_lock) kpi_IOLockUnlock(d.present_lock);
        klog("[malum:kms] HDMI%u set_mode %ux%u@%u.%03uHz failed\n", d.port, timing.width, timing.height,
             timing.refresh_mhz / 1000u, timing.refresh_mhz % 1000u);
        return false;
    }

    if (!g_hvs.valid()) (void)g_hvs.map(kHvs6PhysBase, kHvs6MmioSize);
    auto *new_md = reinterpret_cast<IOMemoryDescriptor *>(target_desc);
    kpi_OSObject_retain(reinterpret_cast<const OSObject *>(new_md));

    IOMemoryDescriptor *free_md = nullptr;
    IOMemoryMap *free_map = nullptr;
    platform::UncachedDmaRegion free_kms{};
    RetiredScans free_scan{};

    if (d.fb_lock) kpi_IOLockLock(d.fb_lock);
    free_md = d.fb_md_retired;
    free_map = d.fb_map_retired;
    d.fb_md_retired = d.fb_md;
    d.fb_map_retired = d.fb_map;

    if (allocated_new) {
        free_kms = kms_fb_retired;
        kms_fb_retired = kms_fb;
        kms_fb = next_fb;
    }

    d.fb = {target_pa,
            timing.width,
            timing.height,
            stride,
            static_cast<uint32_t>(target_size),
            timing.hdr_peak ? d.hdr_white : 0u};
    d.fb_md = new_md;
    d.fb_map = nullptr;
    d.fb_pixels = reinterpret_cast<uint8_t *>(target_va);
    d.fb_frame_bytes = frame_bytes;
    d.fb_double_buffered = false;
    d.fb_back_idx = 0u;
    d.fb_is_firmware = true;
    __atomic_store_n(&d.fb_dram, true, __ATOMIC_RELEASE);
    d.kms_active = true;
    d.active_kms_timing = timing;
    d.active_refresh_mhz = timing.refresh_mhz;

    g_hvs_d0 = res.hvs_d0;
    d.hvs_ch = d.port;
    d.hvs_orig_dl = dlist_slot;
    d.scan_layout = {};
    d.hvs_active_slot = dlist_slot;
    for (uint32_t i = 0u; i < 8u; ++i)
        d.hvs_primary[i] = res.hvs_primary[i];

    free_scan = retire_small_scans_locked(d, frame_bytes);
    d.scan_stats.settle();
    d.scan_pending = false;
    d.scan_broken = false;
    d.present_failed = false;
    d.rejected_presents = 0u;
    d.direct_state = 0u;
    d.conversions.invalid = true;
    d.direct_shown = 0u;

    d.offscreen = false;
    if (d.cursor_memory.valid()) {
        load_filter(d); // the first output after a start without a monitor
        d.hvs_cursor_ready = true;
        commit_planes_locked(d, true); // HDR has different pixels for the pointer
    }
    ++d.fb_phys_gen;
    ++d.fb_generation;
    if (d.fb_lock) kpi_IOLockUnlock(d.fb_lock);
    d.direct_closed = false;
    if (d.present_lock) kpi_IOLockUnlock(d.present_lock);

    free_scan.release();
    free_kms.release();
    if (free_map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(free_map));
    if (free_md) kpi_OSObject_release(reinterpret_cast<const OSObject *>(free_md));

    if (g_prov_instance) {
        auto *prov = static_cast<IOService *>(g_prov_instance);
        if (!d.secondary) {
            kpi_IORegistryEntry_setPropU64(prov, "width", d.fb.width, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "height", d.fb.height, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "stride", d.fb.stride, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsFbPa", d.fb.phys_addr, 64u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsCh0Ctrl", res.hvs_ctrl0, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsPriW1", d.hvs_primary[1], 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsPriW3", d.hvs_primary[3], 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsPclkKHz", res.pclk_hz / 1000u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsRefreshMHz", d.active_refresh_mhz, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsLinkKHz", res.link_hz / 1000u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsDeepColor", res.deep_color, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsGcpConfig", res.gcp_config, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsGcpWord", res.gcp_word, 32u);
            if (d.hvs_cursor_ready) {
                kpi_IORegistryEntry_setPropU64(prov, "MalumHvsFail", 0u, 32u);
                kpi_IORegistryEntry_setPropU64(prov, "MalumHvsCursorReady", 1u, 32u);
            }
        } else {
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsSecFbPa", d.fb.phys_addr, 64u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumHvsSecCtrl", res.hvs_ctrl0, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsSecPclkKHz", res.pclk_hz / 1000u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsSecRefreshMHz", d.active_refresh_mhz, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsSecLinkKHz", res.link_hz / 1000u, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsSecDeepColor", res.deep_color, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsSecGcpConfig", res.gcp_config, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "MalumKmsSecGcpWord", res.gcp_word, 32u);
            if (d.hvs_cursor_ready) {
                kpi_IORegistryEntry_setPropU64(prov, "MalumHvsSecCursorReady", 1u, 32u);
            }
        }
    }
    if (!is_boot && d.has_edid) audio_sink_ready(d.port, d.edid_raw, d.edid_len);
    return true;
}

/* IOMobileFramebufferSetDigitalOutMode (sel=23) passes (color_id, timing_id).
 * Also accept (timing_id, color_id) if a caller swaps the argument order. */
IOReturn apply_digital_out_mode(DisplayState &d, uint32_t arg0, uint32_t arg1) noexcept {
    ModeGuard guard(d);
    uint32_t color_id = arg0;
    uint32_t timing_id = arg1;
    const DisplayModeEntry *chosen = nullptr;
    for (uint32_t i = 0; i < d.mode_count; ++i) {
        if (d.modes[i].timing_id == timing_id) {
            chosen = &d.modes[i];
            break;
        }
    }
    if (!chosen) {
        for (uint32_t i = 0; i < d.mode_count; ++i) {
            if (d.modes[i].timing_id == arg0) {
                chosen = &d.modes[i];
                timing_id = arg0;
                color_id = arg1;
                break;
            }
        }
    }
    if (!chosen) {
        klog("[malum:disp] set_digital_out_mode(0x%x, 0x%x) -> not found (modes=%u)\n", arg0, arg1,
             d.mode_count);
        return kIOReturnBadArgument;
    }

    if (d.fixed_timing && (chosen->width != d.fb.width || chosen->height != d.fb.height)) {
        return kIOReturnUnsupported;
    }

    /* Native BCM2712 HDMI KMS hardware modeset whenever resolution or refresh rate changes. */
    const uint32_t hz_diff = (chosen->refresh_mhz > d.active_refresh_mhz)
                                 ? (chosen->refresh_mhz - d.active_refresh_mhz)
                                 : (d.active_refresh_mhz - chosen->refresh_mhz);
    const uint8_t peak = color_id == kColorIdHdr && d.has_edid ? hdr_peak(d.edid_mode, chosen->pclk_hz) : 0u;
    if (color_id == kColorIdHdr && !peak) return kIOReturnUnsupported;
    const bool need_kms = !d.fixed_timing && hdmi_kms::is_supported() &&
                          (chosen->width != d.fb.width || chosen->height != d.fb.height || hz_diff >= 500u ||
                           (color_id != 0u && (d.fb.hdr_white != 0u) != (peak != 0u)));
    if (need_kms) {
        mbox::EdidTiming t;
        mem_zero(&t, sizeof(t));
        bool have_timing = false;
        if ((chosen->flags & mbox::kEdidFlagHasDtd) && chosen->pclk_hz >= 25000000u &&
            chosen->pclk_hz <= 600000000u && chosen->h_blank > (chosen->h_fp + chosen->h_sw) &&
            chosen->v_blank > (chosen->v_fp + chosen->v_sw)) {
            t.width = chosen->width;
            t.height = chosen->height;
            t.refresh_mhz = chosen->refresh_mhz;
            t.h_blank = chosen->h_blank;
            t.h_fp = chosen->h_fp;
            t.h_sw = chosen->h_sw;
            t.v_blank = chosen->v_blank;
            t.v_fp = chosen->v_fp;
            t.v_sw = chosen->v_sw;
            t.pclk_hz = chosen->pclk_hz;
            t.flags = chosen->flags;
            t.vic = chosen->vic;
            have_timing = true;
        } else {
            mbox::compute_cvt_rb_timing(chosen->width, chosen->height, (chosen->refresh_mhz + 500u) / 1000u,
                                        t);
            have_timing = (t.pclk_hz >= 25000000u && t.pclk_hz <= 600000000u);
        }
        set_hdr(t, peak);
        const bool scdc_ok = !d.has_edid || d.edid_mode.scdc_supported;
        const uint32_t link = t.link_hz();
        const bool usable = have_timing && link <= 600000000u && (link <= 340000000u || scdc_ok);
        /* The old mode stays advertised unless the hardware really switched. */
        if (!usable || !kms_apply_mode(d, t)) {
            klog("[malum:disp] set_digital_out_mode %ux%u@%u: modeset failed, keeping %ux%u\n", chosen->width,
                 chosen->height, chosen->refresh_mhz, d.logical_w, d.logical_h);
            return usable ? kIOReturnIOError : kIOReturnUnsupported;
        }
    }

    if (d.fb_lock) kpi_IOLockLock(d.fb_lock);
    const bool size_changed = (d.logical_w != chosen->width || d.logical_h != chosen->height);
    d.logical_w = chosen->width;
    d.logical_h = chosen->height;
    d.canvas_w = chosen->width;
    d.canvas_h = chosen->height;
    d.active_timing_id = chosen->timing_id;
    if (color_id != 0u) d.active_color_id = color_id;
    ++d.fb_generation;
    if (size_changed) ++d.fb_phys_gen;
    if (d.mfb_instance) {
        *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(d.mfb_instance) + 0x1bf0u) = d.logical_w;
        *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(d.mfb_instance) + 0x1bf4u) = d.logical_h;
        auto *mfb = static_cast<IOService *>(d.mfb_instance);
        kpi_IORegistryEntry_setPropU64(mfb, "DisplayWidth", d.logical_w, 32u);
        kpi_IORegistryEntry_setPropU64(mfb, "DisplayHeight", d.logical_h, 32u);
        kpi_IORegistryEntry_setPropU64(mfb, "canvas-width", d.logical_w, 32u);
        kpi_IORegistryEntry_setPropU64(mfb, "canvas-height", d.logical_h, 32u);
        kpi_IORegistryEntry_setPropU64(mfb, "DPTimingModeId", d.active_timing_id, 32u);
        kpi_IORegistryEntry_setPropU64(mfb, "DPColorModeId", d.active_color_id, 32u);
        kpi_IORegistryEntry_setPropU64(mfb, "DisplayRefreshMHz", chosen->refresh_mhz, 32u);
    }
    if (d.fb_lock) kpi_IOLockUnlock(d.fb_lock);
    klog("[malum:disp] set_digital_out_mode(timing=%u, color=%u) -> %ux%u@%u.%03uHz (phys %ux%u@%u.%03uHz "
         "gen=%u)\n",
         d.active_timing_id, d.active_color_id, d.logical_w, d.logical_h, chosen->refresh_mhz / 1000u,
         chosen->refresh_mhz % 1000u, d.fb.width, d.fb.height, d.active_refresh_mhz / 1000u,
         d.active_refresh_mhz % 1000u, d.fb_generation);
    return kIOReturnSuccess;
}

/* malum_edid_colors=1: macOS gets the display's own colours. Off, because our compositor converts video and
 * RGBA16Float pictures to them, but not 8-bit windows: on a display with many colours those would be too strong. */
[[gnu::cold]] bool edid_colors_wanted() noexcept {
    uint32_t wanted = 0u;
    (void)kpi_PE_parse_boot_argn("malum_edid_colors", &wanted, sizeof(wanted));
    return wanted == 1u;
}

/* How far above SDR white the display goes. In a virtual machine, which this is to macOS, QuartzCore takes that
 * only from a service named AppleParavirtDisplay (BrightnessControl's VMBrtControl). Without it, apps play SDR.
 * `peak` as in the EDID. The number is the bits of a float. */
[[gnu::cold]] void publish_brightness_caps(IOService *mfb, uint8_t peak) noexcept {
    OSObject *caps = kpi_OSDictionary_withCapacity(2u);
    if (!caps) return;
    const uint32_t nits = hdr::nits(peak) > hdr::usual_white ? hdr::nits(peak) : hdr::usual_white;
    dict_set_bool(caps, "BuiltIn", false);
    dict_set_u32(caps, "EDRPotentialHeadroom",
                 u32_to_f32_bits((nits << 16) / hdr::usual_white) - (16u << 23));
    kpi_IORegistryEntry_setPropObj(mfb, "ParavirtBrightnessCaps", caps);
    kpi_OSObject_release(caps);
}

[[gnu::cold, clang::minsize]] void publish_iomfb_display_attributes(DisplayState &d,
                                                                    IOService *mfb) noexcept {
    if (!mfb) return;

    /* The panel's size, also if no mode of that size fits through the port. */
    const auto &m = d.edid_mode;
    const bool panel = d.has_edid && m.native_w >= 640u && m.native_h >= 480u;
    const uint32_t mode_w = (d.has_edid && m.width >= 640u) ? m.width : d.fb.width;
    const uint32_t mode_h = (d.has_edid && m.height >= 480u) ? m.height : d.fb.height;
    const uint32_t nat_w = panel ? m.native_w : mode_w;
    const uint32_t nat_h = panel ? m.native_h : mode_h;
    const uint32_t w_cm = (d.has_edid && d.edid_mode.width_cm > 0u) ? d.edid_mode.width_cm : 53u;
    const uint32_t h_cm = (d.has_edid && d.edid_mode.height_cm > 0u) ? d.edid_mode.height_cm : 30u;

    /* 1. DisplayAttributes dictionary (matching AppleParavirtDisplay::createDisplayAttributes) */
    if (OSObject *disp_attr = kpi_OSDictionary_withCapacity(12u)) {
        if (OSObject *prod = kpi_OSDictionary_withCapacity(6u)) {
            const auto id = mbox::product_identity(d.has_edid ? &m : nullptr, d.edid_raw);
            dict_set_str(prod, "ManufacturerID", id.maker);
            /* The only one that QuartzCore reads, for CGDisplayVendorNumber and the override files. */
            if (id.vendor) dict_set_u32(prod, "LegacyManufacturerID", id.vendor);
            if (d.has_edid && d.edid_mode.serial_text[0])
                dict_set_str(prod, "AlphanumericSerialNumber", d.edid_mode.serial_text);
            dict_set_u32(prod, "ProductID", id.product);
            dict_set_u32(prod, "SerialNumber", id.serial);
            dict_set_str(prod, "ProductName",
                         (d.has_edid && d.edid_mode.monitor_name[0]) ? d.edid_mode.monitor_name
                                                                     : "HDMI Display");
            dict_set_u32(prod, "WeekOfManufacture", id.week);
            dict_set_u32(prod, "YearOfManufacture", id.year);
            dict_set_subdict(disp_attr, "ProductAttributes", prod);
        }

        const bool hdr =
            g_hdr && d.has_edid && m.is_hdmi && m.hdr.ready() && hdmi_kms::is_supported() && !d.fixed_timing;
        const auto c = mbox::published_colors(d.has_edid ? &m : nullptr, edid_colors_wanted(), hdr);
        if (OSObject *chroma = kpi_OSDictionary_withCapacity(3u)) {
            dict_set_subdict(chroma, "Red", make_color_point_dict(c.xy[0], c.xy[1], 0x10000u));
            dict_set_subdict(chroma, "Green", make_color_point_dict(c.xy[2], c.xy[3], 0x10000u));
            dict_set_subdict(chroma, "Blue", make_color_point_dict(c.xy[4], c.xy[5], 0x10000u));
            dict_set_subdict(disp_attr, "Chromaticity", chroma);
        }
        dict_set_subdict(disp_attr, "DefaultWhitePoint", make_color_point_dict(c.xy[6], c.xy[7], 0x10000u));
        dict_set_bool(disp_attr, "DefaultColorSpaceIsSRGB", c.srgb);
        dict_set_bool(disp_attr, "SupportsStandby", true);
        dict_set_bool(disp_attr, "SupportsPQEOTF", hdr);
        dict_set_bool(disp_attr, "SupportsBT2020YCC", hdr);
        dict_set_bool(disp_attr, "SupportsHDRStaticMetadataType1", hdr);
        if (OSObject *light = hdr && m.hdr.peak ? kpi_OSDictionary_withCapacity(3u) : nullptr) {
            const uint32_t peak_q16 = hdr::nits(m.hdr.peak) << 16; /* 16.16 */
            dict_set_u32(light, "Max", peak_q16);
            dict_set_u32(light, "MaxFrameAverage", m.hdr.average ? hdr::nits(m.hdr.average) << 16 : 0u);
            dict_set_u32(
                light, "Min",
                static_cast<uint32_t>(uint64_t{peak_q16} * m.hdr.darkest * m.hdr.darkest / 6502500u));
            dict_set_subdict(disp_attr, "Luminance", light);
        }
        if (hdr) publish_brightness_caps(mfb, m.hdr.peak ? m.hdr.peak : hdr::usual_peak);
        dict_set_u32(disp_attr, "ContinuousFrequencySupport", 0u);
        dict_set_u32(disp_attr, "MaxHorizontalImageSize", w_cm);
        dict_set_u32(disp_attr, "MaxVerticalImageSize", h_cm);
        dict_set_u32(disp_attr, "NativeFormatHorizontalPixels", nat_w);
        dict_set_u32(disp_attr, "NativeFormatVerticalPixels", nat_h);
        dict_set_u32(disp_attr, "PreciseAspectRatio",
                     nat_h ? static_cast<uint32_t>((static_cast<uint64_t>(nat_w) << 16) / nat_h) : 0x1C71Cu);

        kpi_IORegistryEntry_setPropObj(mfb, "DisplayAttributes", reinterpret_cast<OSObject *>(disp_attr));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(disp_attr));
    }

    /* 2. Transport dictionary */
    if (OSObject *transport = kpi_OSDictionary_withCapacity(2u)) {
        dict_set_str(transport, "Upstream", "HDMI");
        dict_set_str(transport, "Downstream", "HDMI");
        kpi_IORegistryEntry_setPropObj(mfb, "Transport", reinterpret_cast<OSObject *>(transport));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(transport));
    }

    /* 3. IOMFBMaxSrcPixels & IOMFBScalingLimits
     * Match real Apple Silicon IOMobileFramebufferShim units: MinScaleFraction=2 (0.5x downscale,
     * unlocking 2x Retina HiDPI scaled modes) and MaxScale=4 (4x upscale), capped at V3D 7.1.7's
     * 4096px max 2D texture width so every HiDPI canvas stays GPU-accelerated. */
    if (OSObject *max_src = kpi_OSDictionary_withCapacity(5u)) {
        dict_set_u32(max_src, "MaxSrcBufferWidth", 4096u);
        dict_set_u32(max_src, "MaxSrcBufferHeight", 2560u);
        dict_set_u32(max_src, "MaxSrcRectWidth", 4096u);
        dict_set_u32(max_src, "MaxSrcRectTotal", 4096u * 2560u);
        dict_set_u32(max_src, "IOMFBMaxCompressedSizeInBytes", 0u);
        kpi_IORegistryEntry_setPropObj(mfb, "IOMFBMaxSrcPixels", reinterpret_cast<OSObject *>(max_src));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(max_src));
    }
    if (OSObject *scale_lim = kpi_OSDictionary_withCapacity(4u)) {
        dict_set_u32(scale_lim, "RGBLayer_MinScaleFraction", 2u);
        dict_set_u32(scale_lim, "RGBLayer_MaxScale", cursor::max_scale);
        dict_set_u32(scale_lim, "YUVLayer_MinScaleFraction", 2u);
        dict_set_u32(scale_lim, "YUVLayer_MaxScale", 4u);
        kpi_IORegistryEntry_setPropObj(mfb, "IOMFBScalingLimits", reinterpret_cast<OSObject *>(scale_lim));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(scale_lim));
    }

    /* 4. ColorElements & TimingElements via Apple's IOAVFamily (matching AppleParavirtDisplay) */
    const int av_rc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOAVFamily");
    const bool has_ioav =
        (av_rc == 0) &&
        (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOAVVideoTimingElement) != 0ULL) &&
        (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOAVVideoColorElement) != 0ULL);
    if (!has_ioav) {
        klog("[malum:disp] IOAVFamily load rc=0x%x (skipping TimingElements/ColorElements)\n", av_rc);
        return;
    }

    const auto add_colors = [](OSObject *to, uint32_t id, uint32_t depth, uint32_t eotf,
                               uint32_t colorimetry) {
        OSObject *ce =
            to ? kpi_IOAVVideoColorElement_withCapabilities(2u, depth, 0u, 0u, eotf, colorimetry, false,
                                                            nullptr, nullptr, nullptr, nullptr)
               : nullptr;
        if (!ce) return;
        auto *raw = reinterpret_cast<uint8_t *>(ce);
        *reinterpret_cast<uint64_t *>(raw + 0x10u) = id;
        *reinterpret_cast<uint32_t *>(raw + 0x18u) = id;
        kpi_OSArray_setObject(to, reinterpret_cast<const OSObject *>(ce));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(ce));
    };
    /* IOAVVideoColorimetry: 10 = sRGB, 9 = BT.2020 RGB. EOTF 2 = PQ.
     * A resolution lists HDR colors only when they fit through the cable. */
    bool any_hdr = false;
    const auto shows_hdr = [&](const DisplayModeEntry &me) {
        return d.has_edid && !d.fixed_timing && hdmi_kms::is_supported() &&
               hdr_peak(d.edid_mode, me.pclk_hz) != 0u;
    };
    for (uint32_t i = 0; i < d.mode_count; ++i)
        any_hdr = any_hdr || shows_hdr(d.modes[i]);
    OSObject *color_arr = kpi_OSArray_withCapacity(1u);
    OSObject *hdr_arr = any_hdr ? kpi_OSArray_withCapacity(2u) : nullptr;
    add_colors(color_arr, kColorIdBase, 8u, 0u, 10u);
    add_colors(hdr_arr, kColorIdBase, 8u, 0u, 10u);
    add_colors(hdr_arr, kColorIdHdr, 10u, 2u, 9u);
    if (OSObject *all = hdr_arr ? hdr_arr : color_arr)
        kpi_IORegistryEntry_setPropObj(mfb, "ColorElements", reinterpret_cast<OSObject *>(all));

    OSObject *timing_arr = kpi_OSArray_withCapacity(d.mode_count ? d.mode_count : 1u);
    OSObject *pref_arr = kpi_OSArray_withCapacity(1u);
    // EDID rarely declares an overscanning TV, so Displays would hide its Underscan slider.
    uint32_t underscan_ui = 1u;
    (void)kpi_PE_parse_boot_argn("malum_underscan_ui", &underscan_ui, sizeof(underscan_ui));
    const auto scan = underscan_ui ? modes::ScanInformation::Overscanned : modes::ScanInformation::Unknown;
    if (timing_arr) {
        for (uint32_t i = 0; i < d.mode_count; ++i) {
            const auto &m = d.modes[i];
            modes::AvTiming td;
            modes::build_av_timing(
                {m.timing_id, m.width, m.height, m.refresh_mhz, m.h_blank, m.h_fp, m.h_sw, m.v_blank, m.v_fp,
                 m.v_sw, m.pclk_hz, (m.flags & mbox::kEdidFlagHPos) != 0,
                 (m.flags & mbox::kEdidFlagVPos) != 0, (m.flags & mbox::kEdidFlagHasDtd) != 0, m.preferred},
                td, scan);
            OSObject *te = kpi_IOAVVideoTimingElement_withData(&td, 2u, 4u);
            if (!te) continue;
            auto *raw = reinterpret_cast<uint8_t *>(te);
            *reinterpret_cast<uint64_t *>(raw + 0x10u) = m.timing_id;
            *reinterpret_cast<uint32_t *>(raw + 0x18u) = 1000u - i;
            if (m.preferred) {
                kpi_IOAVVideoTimingElement_setIsPreferred(te, true);
                if (pref_arr) kpi_OSArray_setObject(pref_arr, reinterpret_cast<const OSObject *>(te));
            }
            if (OSObject *colors = hdr_arr && shows_hdr(m) ? hdr_arr : color_arr)
                kpi_IOAVVideoTimingElement_setColorElements(te, colors);
            kpi_OSArray_setObject(timing_arr, reinterpret_cast<const OSObject *>(te));
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(te));
        }
        kpi_IORegistryEntry_setPropObj(mfb, "TimingElements", reinterpret_cast<OSObject *>(timing_arr));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(timing_arr));
    }
    if (pref_arr) {
        kpi_IORegistryEntry_setPropObj(mfb, "PreferredTimingElements",
                                       reinterpret_cast<OSObject *>(pref_arr));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(pref_arr));
    }
    if (color_arr) kpi_OSObject_release(reinterpret_cast<const OSObject *>(color_arr));
    if (hdr_arr) kpi_OSObject_release(reinterpret_cast<const OSObject *>(hdr_arr));
    klog("[malum:disp] Published DisplayAttributes + %u TimingElements + ColorElements (IOAVFamily OK)\n",
         d.mode_count);
}

/* Geometry, EDID and mode properties of the IOMFB node (at registration and after a hot-plug
 * reconfiguration; WindowServer re-reads them when it gets the hot-plug callout). */
void publish_mode_properties(DisplayState &d, IOService *mfb) noexcept {
    if (!mfb) return;
    /* IOMobileFramebufferLegacy cached width/height fields at +0x1bf0/+0x1bf4 */
    *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(mfb) + 0x1bf0u) = d.logical_w;
    *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(mfb) + 0x1bf4u) = d.logical_h;
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayWidth", d.logical_w, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayHeight", d.logical_h, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "canvas-width", d.logical_w, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "canvas-height", d.logical_h, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "DPTimingModeId", d.active_timing_id, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "DPColorModeId", d.active_color_id, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayCount", g_display_count, 32u);
    kpi_IORegistryEntry_setPropBool(mfb, "MalumDoubleBuffered", d.fb_double_buffered);
    if (d.has_edid) {
        kpi_IORegistryEntry_setPropU64(mfb, "DisplayNativeWidth", d.edid_mode.width, 32u);
        kpi_IORegistryEntry_setPropU64(mfb, "DisplayNativeHeight", d.edid_mode.height, 32u);
        kpi_IORegistryEntry_setPropU64(mfb, "DisplayRefreshMHz", d.edid_mode.refresh_mhz, 32u);
        if (OSData *edid_data = kpi_OSData_withBytes(d.edid_raw, d.edid_len)) {
            kpi_IORegistryEntry_setPropObj(mfb, "IODisplayEDID", reinterpret_cast<OSObject *>(edid_data));
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(edid_data));
        }
    }
    publish_iomfb_display_attributes(d, mfb);
}
uint32_t mfb_get_framebuffer_id(const void *self) noexcept {
    return mfb_display(self).mfb_display_id;
}
OSObject *alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}

template <typename Ret, typename... Args> inline Ret vcall(void *obj, uint32_t slot, Args... args) noexcept {
    auto *vt = *reinterpret_cast<uint64_t **>(obj);
    using Fn = Ret (*)(void *, Args...);
    return reinterpret_cast<Fn>(vt[slot])(obj, args...);
}

IOSurfaceRoot *get_surface_root() noexcept {
    if (g_surface_root) return g_surface_root;
    OSDictionary *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
    if (!match) return nullptr;
    IOService *svc = kpi_IOService_copyMatchingService(match);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
    if (svc) {
        g_surface_root = reinterpret_cast<IOSurfaceRoot *>(svc);
    }
    return g_surface_root;
}

/* Display sleep. The firmware's blanking is not known to reach an output whose mode the driver set, so its
 * lists are emptied as well. (The mode setting turns on the HVS background fill that an empty list needs.) */
bool set_display_blank(DisplayState &d, bool blank) noexcept {
    bool listed = false;
    if (d.fb_lock && !(g_display_off & kOffBlankList)) {
        kpi_IOLockLock(d.fb_lock);
        listed = d.kms_active && d.hvs_cursor_ready && d.cursor_memory.valid();
        if (listed || !blank) d.blanked = blank;
        if (listed) commit_planes_locked(d);
        kpi_IOLockUnlock(d.fb_lock);
    }
    const bool firmware = dual_displays_published() ? mbox::blank_screen_on_display(d.firmware_index, blank)
                                                    : mbox::blank_screen(blank);
    return listed || firmware;
}

/* =========================================================================
 * Framebuffer user client virtual methods
 * ========================================================================= */
void mfb_uc_dtor_d1(void *self) noexcept {
    auto *st = uc_state(self);
    auto &d = st->display ? *st->display : g_primary;
    if (IOLock *lk = st->lock) {
        kpi_IOLockLock(lk);
        st->closed = true;
        if (!st->powered) {
            st->powered = true;
            (void)set_display_blank(d, false);
        }
        kpi_IOLockUnlock(lk);
    }
    // After `closed`: a racing registerNotificationPort either got in before (dropped here)
    // or sees the client closed.
    notify_forget(self);
    if (IOLock *lk = st->lock) {
        st->lock = nullptr;
        kpi_IOLockFree(lk);
    }
    if (g_mfb_uc_base_dtor) g_mfb_uc_base_dtor(self);
}

void mfb_uc_dtor_d0(void *self) noexcept {
    mfb_uc_dtor_d1(self);
    kpi_IOFreeData(self, kUcInstanceSize);
}

bool mfb_uc_initWithTask4(void *self, task_t task, void *security, uint32_t type,
                          OSDictionary *props) noexcept {
    if (!kpi_IOUserClient_initWithTask4(self, task, security, type, props)) return false;
    auto *st = uc_state(self);
    mem_zero(st, sizeof(*st));
    st->owner = task;
    st->lock = kpi_IOLockAlloc();
    st->powered = true;
    st->background = 0xff000000u;
    return st->lock != nullptr;
}

IOReturn mfb_uc_clientClose(void *self) noexcept {
    auto *st = uc_state(self);
    auto &d = st->display ? *st->display : g_primary;
    if (st->lock) {
        kpi_IOLockLock(st->lock);
        st->closed = true;
        st->swaps.cancel_all();
        /* A client that powered the display off and then exited (or crashed) must not leave
         * HDMI blanked for everyone else. */
        if (!st->powered) {
            st->powered = true;
            (void)set_display_blank(d, false);
        }
        kpi_IOLockUnlock(st->lock);
    }
    notify_forget(self); // after `closed`, see mfb_uc_registerNotificationPort
    kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

// Keep both retained objects alive for exactly one synchronous draw.
static bool paint_surface(IOSurfaceRoot *root, task_t owner, scanout::Canvas target,
                          scanout::SoftwareFrame &frame,
                          const scanout::SoftwareFrame::Plane &plane) noexcept {
    auto *surface = kpi_IOSurfaceRoot_lookupSurface(root, plane.surface, owner);
    if (!surface) return false;
    auto *memory = kpi_IOSurface_getMemoryDescriptor(surface);
    auto *mapping = memory ? kpi_IOMemoryDescriptor_map(memory, 0) : nullptr;
    bool accepted = false;
    if (mapping) {
        const auto *base = reinterpret_cast<const uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(mapping));
        const scanout::Image image{base, kpi_IOSurface_getWidth(surface), kpi_IOSurface_getHeight(surface),
                                   kpi_IOSurface_getBytesPerRow(surface),
                                   kpi_IOMemoryDescriptor_getLength(memory)};
        accepted = frame.paint(target, plane, image);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mapping));
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(surface));
    return accepted;
}

// A cursor swap can arrive without a desktop swap. Consume its pixels while
// the submitting task still owns the surface, even if it reused the same ID.
__attribute__((noinline)) static void submit_cursor(MfbUcState &client,
                                                    const cursor::Update &update) noexcept {
    auto &d = *client.display;
    if (!d.fb_lock) return;
    auto *root = update.surface ? get_surface_root() : nullptr;
    auto *surface = root ? kpi_IOSurfaceRoot_lookupSurface(root, update.surface, client.owner) : nullptr;
    auto *memory = surface ? kpi_IOSurface_getMemoryDescriptor(surface) : nullptr;
    auto *map = memory ? kpi_IOMemoryDescriptor_map(memory, 0) : nullptr;
    scanout::Image image{};
    const uint32_t format = surface ? kpi_IOSurface_getPixelFormat(surface) : 0;
    if (map) {
        image = {reinterpret_cast<const uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(map)),
                 kpi_IOSurface_getWidth(surface), kpi_IOSurface_getHeight(surface),
                 kpi_IOSurface_getBytesPerRow(surface), kpi_IOMemoryDescriptor_getLength(memory)};
    }
    const bool visible = update.surface && update.accepts(image, format);
    kpi_IOLockLock(d.fb_lock);
    if (visible && d.pointer.pixels) {
        const auto change = d.pointer.refresh(update, image);
        if (change != cursor::Snapshot::unchanged)
            commit_planes_locked(d, change == cursor::Snapshot::bitmap);
    } else if (d.pointer.rect.width) {
        d.pointer.rect = {};
        commit_planes_locked(d);
    }
    kpi_IOLockUnlock(d.fb_lock);
    if (map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
    if (surface) kpi_OSObject_release(reinterpret_cast<const OSObject *>(surface));
}

// QuartzCore applies the Underscan slider by shrinking layer 0's destination and leaves the
// scaling to the display controller. The property shows the last one for debugging.
static void place_desktop(DisplayState &d, scanout::Rect r) noexcept {
    kpi_IOLockLock(d.fb_lock);
    const auto &o = d.swap_destination;
    const bool moved = o.x != r.x || o.y != r.y || o.width != r.width || o.height != r.height;
    if (moved) {
        d.swap_destination = r;
        commit_planes_locked(d);
    }
    kpi_IOLockUnlock(d.fb_lock);
    if (moved && g_prov_instance)
        kpi_IORegistryEntry_setPropU64(static_cast<IOService *>(g_prov_instance),
                                       d.secondary ? "MalumSwapDestination1" : "MalumSwapDestination",
                                       uint64_t(uint16_t(r.x)) << 48 | uint64_t(uint16_t(r.y)) << 32 |
                                           uint64_t(uint16_t(r.width)) << 16 | uint16_t(r.height),
                                       64u);
}

/* After present_display_swap: a swap that is not waiting for the GPU either was flipped to or needs no flip. */
void frame_info_presented(DisplayState &d, uint32_t swap, bool ok) noexcept {
    if (!__atomic_load_n(&g_info_on, __ATOMIC_ACQUIRE) || !d.fb_lock) return;
    if (!ok) {
        kpi_IOLockLock(d.fb_lock);
        d.info.queue.cancel(swap);
        kpi_IOLockUnlock(d.fb_lock);
    } else if (!__atomic_load_n(&d.direct_state, __ATOMIC_ACQUIRE)) {
        frame_info_swap(d, nullptr);
    }
}

/* Runs with st->lock held. The lock is given up while a desktop frame is presented, which can wait for the
 * GPU and for a free buffer: meanwhile the client can still move the pointer. `ticket` gets the swap's. */
IOReturn handle_swap_submit(MfbUcState *st, const uint32_t *in, uint32_t in_size, uint32_t &ticket) noexcept {
    auto &d = *st->display;
    if (!in || in_size < 0x108u) return kIOReturnBadArgument;
    const bool routed = dual_swaps_active();
    if (routed && in_size != 0x6e0u) return kIOReturnUnsupported;
    // 26B131 SwapBegin stores the returned ticket at +0x98. Older clients
    // are serialized by the connection, with no verified ticket contract.
    ticket = in_size == 0x6e0u ? in[0x98u / 4u] : st->swaps.issued;
    if (!st->swaps.claim(ticket)) return kIOReturnNotReady;
    if (st->display->secondary && !routed) return kIOReturnNotReady;
    if (routed && __atomic_load_n(&g_dual_task, __ATOMIC_ACQUIRE) != st->owner) {
        return kIOReturnUnsupported;
    }

    // 26B131 uses a per-layer update mask. Cursor-only submissions must
    // neither acquire a desktop buffer nor wait for a primary GPU job.
    if (in_size == 0x6e0u) {
        const uint32_t updates = in[0x14cu / 4u];
        const uint32_t disabled = in[0x150u / 4u];
        const uint32_t sids[4] = {in[0x9cu / 4u], in[0xa0u / 4u], in[0xa4u / 4u], in[0xa8u / 4u]};
        if (routed) {
            for (uint32_t layer = 2u; layer < 4u; ++layer) {
                if ((updates & ~disabled & (1u << layer)) && sids[layer]) return kIOReturnUnsupported;
            }
        }
        if (!d.secondary && (updates & ~disabled & 1u) && sids[0]) {
            const uint64_t count = (__atomic_load_n(&g_desktop_swap, __ATOMIC_RELAXED) >> 32) + 1u;
            __atomic_store_n(&g_desktop_swap, count << 32 | sids[0], __ATOMIC_RELEASE);
        }
        if (const uint32_t white = hdr::swap_white(in)) set_hdr_white(d, white);
        const bool early = (g_display_off & kOffCursorFirst) == 0u;
        const uint64_t begun = st->begun_us;
        const auto move_pointer = [&]() noexcept {
            submit_cursor(*st, cursor::Update::read(in));
            g_swap_times.cursor.add(now_usec() - begun);
        };
        if (early && (updates & cursor::mask)) move_pointer();
        // The structure starts with the time the client asked for (IOMobileFramebufferSwapSetTimestamp).
        const bool tell = g_notify.info_wanted(d.secondary);
        const bool desktop =
            routed && (updates & 1u) != 0u && (disabled & 1u) == 0u && sids[0] != 0u && st->powered;
        const frameinfo::Swap told{in[0] | uint64_t(in[1]) << 32, 0ULL,     0ULL, ticket,
                                   desktop ? sids[0] : 0u,        uc_of(st)};
        if (tell) frame_info_swap(d, &told);
        if (desktop) {
            if (early) kpi_IOLockUnlock(st->lock);
            const IOReturn ret = present_display_swap(st, sids[0]);
            if (tell) frame_info_presented(d, ticket, ret == kIOReturnSuccess);
            if (early) {
                kpi_IOLockLock(st->lock);
                if (st->closed) return kIOReturnNotOpen;
            }
            if (ret != kIOReturnSuccess) return ret;
        }
        if (!early && (updates & cursor::mask)) move_pointer();
        if ((updates & ~disabled & 1u) && d.fb_lock) place_desktop(d, underscan::swap_destination(in));
        for (uint32_t i = 0; i < 4u; ++i) {
            if (updates & (1u << i)) st->last_surface_id[i] = (disabled & (1u << i)) ? 0u : sids[i];
        }
        return kIOReturnSuccess;
    }

    scanout::SoftwareFrame frame(in, in_size, st->background);
    st->background = frame.background;
    if (!frame.count) return kIOReturnSuccess;
    auto *root = get_surface_root();
    if (!root) return kIOReturnSuccess;

    if (d.fb_lock) kpi_IOLockLock(d.fb_lock);
    if (st->powered && d.fb_pixels && uint64_t(d.fb.stride) * d.fb.height <= d.fb_frame_bytes) {
        const uint32_t target_idx = d.fb_double_buffered ? d.fb_back_idx : 0u;
        uint8_t *dst_fb = d.fb_pixels + static_cast<size_t>(target_idx) * d.fb_frame_bytes;
        const scanout::Canvas target{dst_fb, d.fb.width, d.fb.height, d.fb.stride};
        for (unsigned n = 0; n < frame.count; ++n) {
            const auto &plane = frame.planes[n];
            if (paint_surface(root, st->owner, target, frame, plane))
                st->last_surface_id[plane.slot] = plane.surface;
        }
        if (frame.painted) {
            cpu_cache_clean_inv(dst_fb, d.fb_frame_bytes);
            if (d.fb_double_buffered) {
                /* Tear-free 60 Hz hardware HDMI page-flip synchronized to VideoCore VSync */
                if (d.has_edid) mbox::wait_vsync();
                mbox::set_virtual_offset(0u, target_idx * d.fb.height);
                const uint64_t flip_now = now_usec();
                if (d.last_flip_us != 0ULL && flip_now > d.last_flip_us) {
                    const uint64_t dt = flip_now - d.last_flip_us;
                    if (dt < 1000000ULL) d.frame_dt_accum_us += dt;
                }
                d.last_flip_us = flip_now;
                ++d.vsync_flips;
                if ((d.vsync_flips % 300ULL) == 0ULL && d.vsync_flips > 0ULL) {
                    const uint64_t avg_us = d.frame_dt_accum_us / d.vsync_flips;
                    klog("[malum:disp] VSync telemetry: flips=%llu avg_frame=%llu us\n",
                         static_cast<unsigned long long>(d.vsync_flips),
                         static_cast<unsigned long long>(avg_us));
                }
                d.fb_back_idx = target_idx ^ 1u;
            }
        }
    }
    if (d.fb_lock) kpi_IOLockUnlock(d.fb_lock);

    return kIOReturnSuccess;
}

IOReturn mfb_uc_externalMethod(void *self, uint32_t selector, IOExternalMethodArguments *args,
                               IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    auto *st = uc_state(self);
    if (!st->display) return kIOReturnNotReady;
    auto &d = *st->display;
    if (!st->lock) return kIOReturnNotOpen;
    const bool swap = selector == 4u || selector == 5u;
    const uint64_t entered = swap ? now_usec() : 0ULL;
    kpi_IOLockLock(st->lock);
    if (st->closed) {
        kpi_IOLockUnlock(st->lock);
        return kIOReturnNotOpen;
    }
    if (swap) g_swap_times.lock.add(now_usec() - entered);

    IOReturn ret = kIOReturnUnsupported;
    switch (selector) {
    case 4u: { /* SwapBegin */
        if (st->swaps.open) {
            ret = kIOReturnBusy;
        } else if (!args->scalarOutput || !args->scalarOutputCount) {
            ret = kIOReturnBadArgument;
        } else {
            st->begun_us = entered;
            args->scalarOutput[0] = st->swaps.begin();
            args->scalarOutputCount = 1;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 5u: { /* SwapSubmit */
        uint32_t ticket = 0u;
        ret = handle_swap_submit(st, static_cast<const uint32_t *>(args->structureInput),
                                 args->structureInputSize, ticket);
        if (ret == kIOReturnSuccess) st->swaps.complete(ticket);
        g_swap_times.submit.add(now_usec() - entered);
        break;
    }
    case 6u: { /* SwapWait / Poll */
        if (!args->scalarInput || args->scalarInputCount < 2u)
            ret = kIOReturnBadArgument;
        else
            ret = st->swaps.ready(args->scalarInput[0], args->scalarInput[1]) ? kIOReturnSuccess
                                                                              : kIOReturnNotReady;
        break;
    }
    case 7u: { /* GetID */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            args->scalarOutput[0] = d.mfb_display_id;
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 8u: { /* GetDisplaySize */
        if (!args->scalarOutput || args->scalarOutputCount < 2u) {
            ret = kIOReturnBadArgument;
        } else {
            args->scalarOutput[0] = d.logical_w ? d.logical_w : d.fb.width;
            args->scalarOutput[1] = d.logical_h ? d.logical_h : d.fb.height;
            args->scalarOutputCount = 2u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 12u: { /* RequestPowerChange */
        if (!args->scalarInput || args->scalarInputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            const bool on = args->scalarInput[0] != 0ULL;
            if (!dual_displays_published()) {
                st->powered = on;
                (void)set_display_blank(d, !on);
                ret = kIOReturnSuccess;
            } else if (on == st->powered || set_display_blank(d, !on)) {
                st->powered = on;
                ret = kIOReturnSuccess;
            } else {
                ret = kIOReturnIOError;
            }
        }
        break;
    }
    case 17u: { /* SetGammaTable (0xc0c bytes) */
        if (!args->structureInput || args->structureInputSize < kGammaTableSize) {
            ret = kIOReturnBadArgument;
        } else {
            if (!d.gamma_table) {
                d.gamma_table = static_cast<uint8_t *>(kpi_IOMallocData(kGammaTableSize));
            }
            if (d.gamma_table) {
                mem_copy(d.gamma_table, args->structureInput, kGammaTableSize);
                d.gamma_valid = true;
            }
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 27u: { /* GetGammaTable (0xc0c bytes) */
        if (!args->structureOutput || args->structureOutputSize < kGammaTableSize) {
            ret = kIOReturnBadArgument;
        } else {
            if (d.gamma_table && d.gamma_valid) {
                mem_copy(args->structureOutput, d.gamma_table, kGammaTableSize);
            } else {
                mem_zero(args->structureOutput, kGammaTableSize);
            }
            args->structureOutputSize = kGammaTableSize;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 23u: { /* SetDigitalOutMode(color_id, timing_id) */
        if (!args->scalarInput || args->scalarInputCount < 2u) {
            ret = kIOReturnBadArgument;
        } else {
            ret = apply_digital_out_mode(d, static_cast<uint32_t>(args->scalarInput[0]),
                                         static_cast<uint32_t>(args->scalarInput[1]));
        }
        break;
    }
    case 24u: { /* GetHDCPDownstreamState (stOut=0x10) */
        if (!args->structureOutput || args->structureOutputSize < 0x10u) {
            ret = kIOReturnBadArgument;
        } else {
            mem_zero(args->structureOutput, 0x10u);
            args->structureOutputSize = 0x10u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 25u: { /* GetDigitalOutState: 1 = a monitor is attached and scanned out, 0 = none */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            args->scalarOutput[0] = __atomic_load_n(&d.digital_out_state, __ATOMIC_ACQUIRE);
            uc_state(self)->known.learned(args->scalarOutput[0]);
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 42u: { /* GetExternalMirroringCapability (stOut=0x14) */
        if (!args->structureOutput || args->structureOutputSize < 0x14u) {
            ret = kIOReturnBadArgument;
        } else {
            mem_zero(args->structureOutput, 0x14u);
            args->structureOutputSize = 0x14u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 49u: { /* SurfaceIsReplaceable(sid) -> 0 */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            args->scalarOutput[0] = 0ULL;
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 68u: { /* SetParameter(id), values */
        const auto *values = static_cast<const uint64_t *>(args->structureInput);
        if (args->scalarInput && args->scalarInputCount > 0u && values &&
            args->structureInputSize >= sizeof(*values)) {
            if (args->scalarInput[0] == kParameterUiScale)
                set_hdr_white(d, (values[0] * 100u + 0x8000u) >> 16);
        }
        ret = kIOReturnSuccess;
        break;
    }
    case 51u: { /* SetColorRemapMode */
        if (!args->scalarInput || args->scalarInputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            d.color_remap_mode = static_cast<uint32_t>(args->scalarInput[0]);
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 53u: { /* SetCanvasSize (supports up to 4096x2560 for 2x HiDPI/Retina backing buffers) */
        if (args->scalarInput && args->scalarInputCount >= 2u && args->scalarInput[0] >= 640ULL &&
            args->scalarInput[0] <= 4096ULL && args->scalarInput[1] >= 480ULL &&
            args->scalarInput[1] <= 2560ULL && d.mfb_instance) {
            const uint32_t cw = static_cast<uint32_t>(args->scalarInput[0]);
            const uint32_t ch = static_cast<uint32_t>(args->scalarInput[1]);
            if (d.fb_lock) kpi_IOLockLock(d.fb_lock);
            if (d.canvas_w != cw || d.canvas_h != ch) {
                d.canvas_w = cw;
                d.canvas_h = ch;
                ++d.fb_phys_gen;
            }
            if (d.fb_lock) kpi_IOLockUnlock(d.fb_lock);
            auto *mfb = static_cast<IOService *>(d.mfb_instance);
            kpi_IORegistryEntry_setPropU64(mfb, "canvas-width", cw, 32u);
            kpi_IORegistryEntry_setPropU64(mfb, "canvas-height", ch, 32u);
        }
        ret = kIOReturnSuccess;
        break;
    }
    case 67u: { /* SPLCGetBrightness -> 1.0 (16.16) */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            args->scalarOutput[0] = 0x10000ULL;
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 74u: { /* SupportedFrameInfo(index) -> number of tags, flags; name[64] (sOut=2, stOut=0x40) */
        const uint32_t tags = (g_display_off & kOffFrameInfo) ? 0u : frameinfo::kTags;
        const uint64_t tag = args->scalarInput && args->scalarInputCount ? args->scalarInput[0] : 0ULL;
        if (args->structureOutput && args->structureOutputSize > 0u) {
            mem_zero(args->structureOutput, args->structureOutputSize);
            if (tag < tags && args->structureOutputSize >= sizeof(frameinfo::kTagNames[0]))
                mem_copy(args->structureOutput, frameinfo::kTagNames[tag], sizeof(frameinfo::kTagNames[0]));
        }
        if (args->scalarOutput && args->scalarOutputCount >= 2u) {
            args->scalarOutput[0] = tags;
            args->scalarOutput[1] = 0ULL;
            args->scalarOutputCount = 2u;
        }
        ret = tag && tag >= tags ? kIOReturnBadArgument : kIOReturnSuccess;
        break;
    }
    case 73u: /* SetTagMask {type, mask} */
        if (args->scalarInput && args->scalarInputCount >= 2u &&
            args->scalarInput[0] == hotplug::kNotifyFrameInfo && g_notify_lock) {
            kpi_IOLockLock(g_notify_lock);
            (void)g_notify.set_tags(self, static_cast<uint32_t>(args->scalarInput[1]));
            kpi_IOLockUnlock(g_notify_lock);
        }
        ret = kIOReturnSuccess;
        break;
    case 77u: { /* GetCurrentAbsoluteTime */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            uint64_t ticks = 0ULL;
            asm volatile("mrs %0, cntpct_el0" : "=r"(ticks));
            args->scalarOutput[0] = ticks;
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 78u: { /* SetBlock */
        if (st->block_log_count < 8u) {
            ++st->block_log_count;
            klog("[malum:display] set_block type=0x%llx sub=0x%llx stIn=0x%x\n",
                 (args->scalarInput && args->scalarInputCount > 0u) ? args->scalarInput[0] : 0ULL,
                 (args->scalarInput && args->scalarInputCount > 1u) ? args->scalarInput[1] : 0ULL,
                 args->structureInputSize);
        }
        ret = kIOReturnSuccess;
        break;
    }
    case 79u: { /* GetBlock (type 0x41 = IOMobileFramebufferGetDigitalOutMode, 0x2c bytes) */
        const uint64_t btype =
            (args->scalarInput && args->scalarInputCount > 0u) ? args->scalarInput[0] : 0ULL;
        if (btype == 0x41ULL) {
            if (!args->structureOutput || args->structureOutputSize < 8u) {
                ret = kIOReturnBadArgument;
            } else {
                mem_zero(args->structureOutput, args->structureOutputSize);
                auto *out32 = static_cast<uint32_t *>(args->structureOutput);
                out32[0] = d.active_color_id;
                out32[1] = d.active_timing_id;
                ret = kIOReturnSuccess;
            }
        } else {
            if (st->block_log_count < 8u) {
                ++st->block_log_count;
                klog("[malum:display] get_block unsupported type=0x%llx sub=0x%llx stOut=0x%x\n", btype,
                     (args->scalarInput && args->scalarInputCount > 1u) ? args->scalarInput[1] : 0ULL,
                     args->structureOutputSize);
            }
            ret = kIOReturnUnsupported;
        }
        break;
    }
    case 83u: { /* DisplayedFbSurface(layer) -> IOSurfaceID */
        if (!args->scalarInput || args->scalarInputCount < 1u || !args->scalarOutput ||
            args->scalarOutputCount < 1u || args->scalarInput[0] > 3ULL) {
            ret = kIOReturnBadArgument;
        } else {
            args->scalarOutput[0] = st->last_surface_id[args->scalarInput[0]];
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 72u: { /* SetNotify {callback, refcon, type, tag mask} */
        if (!args->scalarInput || args->scalarInputCount < 3u) {
            ret = kIOReturnBadArgument;
        } else {
            ret = mfb_uc_set_notify(self, st->owner, args->scalarInput[0], args->scalarInput[1],
                                    static_cast<uint32_t>(args->scalarInput[2]));
        }
        break;
    }
    case 52u: /* SwapCancel */
        if (!args->scalarInput || !args->scalarInputCount)
            ret = kIOReturnBadArgument;
        else
            ret = st->swaps.claim(args->scalarInput[0]) ? kIOReturnSuccess : kIOReturnNotReady;
        break;
    case 81u: /* SwapCancelAll */
        st->swaps.cancel_all();
        ret = kIOReturnSuccess;
        break;
    case 91u:   /* SwapGetCurrent */
    case 92u: { /* SwapCancelAllGetCurrent */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            if (selector == 92u) st->swaps.cancel_all();
            args->scalarOutput[0] = st->swaps.accepted;
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 13u: /* EnableStats */
    case 20u: /* SwapSignal */
    case 22u: /* SetDisplayDevice */
    case 30u: /* EnableDisableDithering */
    case 31u: /* SetUnderrunColor */
    case 33u: /* EnableDisableVideoPowerSavings */
    case 43u: /* SetRenderingAngle */
    case 44u: /* SetOverscanSafeRegion */
    case 50u: /* SetBrightnessCorrection */
    case 55u: /* SetMatrix */
    case 66u: /* SPLCSetBrightness */
    case 69u: /* SwapSetColorMatrix */
    case 84u: /* SetContrast */
    case 87u: /* AnnounceNextSwapPTS */
    case 88u: /* MapDisplayType (macOS 27 WindowServer hook) */
    case 89u: /* SetClamshellState */
        ret = kIOReturnSuccess;
        break;
    case 14u: /* SetFlags */
    case 15u: /* SetDebugFlags */
    case 57u: /* GetColorRemapMode */
    case 80u: /* GetLinkQuality */
    case 82u: /* GetProtectionOptions (0 = no HDCP required) */
        if (args->scalarOutput && args->scalarOutputCount >= 1u) {
            args->scalarOutput[0] = (selector == 57u) ? static_cast<uint64_t>(d.color_remap_mode) : 0ULL;
            args->scalarOutputCount = 1u;
        }
        ret = kIOReturnSuccess;
        break;
    case 18u: { /* IsMainDisplay */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            args->scalarOutput[0] = d.secondary ? 0u : 1u;
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 28u: { /* GetDotPitch (16.16 fixed point DPI) */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            args->scalarOutput[0] = static_cast<uint64_t>(compute_dpi_u32(d)) << 16;
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 90u: { /* GetDotPitchFloat (IEEE-754 float DPI bits) */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) {
            ret = kIOReturnBadArgument;
        } else {
            args->scalarOutput[0] = static_cast<uint64_t>(u32_to_f32_bits(compute_dpi_u32(d)));
            args->scalarOutputCount = 1u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 29u: { /* GetDisplayArea / GetCanvasSize */
        if (!args->structureOutput || args->structureOutputSize < 8u) {
            ret = kIOReturnBadArgument;
        } else {
            auto *out = static_cast<uint32_t *>(args->structureOutput);
            out[0] = d.logical_w ? d.logical_w : d.fb.width;
            out[1] = d.logical_h ? d.logical_h : d.fb.height;
            args->structureOutputSize = 8u;
            ret = kIOReturnSuccess;
        }
        break;
    }
    case 123u: { /* GetScanoutGeometry -> [physical width, physical height, HDMI port, connected?] */
        if (!args->scalarOutput || args->scalarOutputCount < 3u) {
            ret = kIOReturnBadArgument;
            break;
        }
        if (d.fb_lock) kpi_IOLockLock(d.fb_lock);
        args->scalarOutput[0] = d.fb.width;
        args->scalarOutput[1] = d.fb.height;
        args->scalarOutput[2] = d.port;
        if (args->scalarOutputCount >= 4u) {
            args->scalarOutput[3] = __atomic_load_n(&d.digital_out_state, __ATOMIC_ACQUIRE);
            args->scalarOutputCount = 4u;
        } else {
            args->scalarOutputCount = 3u;
        }
        if (d.fb_lock) kpi_IOLockUnlock(d.fb_lock);
        ret = kIOReturnSuccess;
        break;
    }
    default:
        ret = kIOReturnUnsupported;
        break;
    }

    kpi_IOLockUnlock(st->lock);
    return ret;
}

IOReturn mfb_newUserClient5(void *self, task_t owning_task, void *security_id, uint32_t type,
                            OSDictionary *properties, IOUserClient **handler) noexcept {
    if (!handler) return kIOReturnBadArgument;
    klog("[malum:display] newUserClient(type=%u) opening!\n", type);
    void *mem = kpi_IOMallocData(kUcInstanceSize);
    if (!mem) return kIOReturnNoMemory;
    mem_zero(mem, kUcInstanceSize);

    kpi_IOUserClient_ctor(mem, g_mfb_uc_meta.as_meta());
    install_vptr(mem, g_mfb_uc_vptr);
    kpi_OSMetaClass_instanceConstructed(g_mfb_uc_meta.as_meta());

    auto *uc_svc = static_cast<IOService *>(mem);
    if (!mfb_uc_initWithTask4(mem, owning_task, security_id, type, properties)) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
        return kIOReturnError;
    }
    uc_state(mem)->display = &mfb_display(self);
    auto *provider = static_cast<IOService *>(self);
    if (!kpi_IOService_attach(uc_svc, provider)) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
        return kIOReturnError;
    }
    if (!kpi_IOService_start(uc_svc, provider)) {
        kpi_IOService_terminate(uc_svc, 0u);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
        return kIOReturnError;
    }
    *handler = static_cast<IOUserClient *>(mem);
    return kIOReturnSuccess;
}

IOReturn mfb_newUserClient4(void *self, task_t owning_task, void *security_id, uint32_t type,
                            IOUserClient **handler) noexcept {
    return mfb_newUserClient5(self, owning_task, security_id, type, nullptr, handler);
}

bool create_mobile_framebuffer(DisplayState &d, IOService *prov) noexcept {
    if (!prov || !g_mfb_vptr || d.mfb_instance) return false;
    d.mfb_instance = kpi_IOMallocData(kMfbInstanceSize);
    if (!d.mfb_instance) return false;
    mem_zero(d.mfb_instance, kMfbInstanceSize);
    auto *mfb = static_cast<IOService *>(d.mfb_instance);
    kpi_IOMobileFramebufferLegacy_ctor(mfb, g_mfb_meta.as_meta());
    install_vptr(mfb, g_mfb_vptr);
    kpi_OSMetaClass_instanceConstructed(g_mfb_meta.as_meta());
    if (!kpi_IOService_init(mfb, nullptr)) {
        d.mfb_instance = nullptr;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mfb));
        return false;
    }

    build_display_mode_table(d);

    // Not our own name: macOS looks for publish_brightness_caps() under this one.
    kpi_IORegistryEntry_setName(mfb, "AppleParavirtDisplay", nullptr);
    // Both displays have that name. This gives each its own path.
    kpi_IORegistryEntry_setLocation(mfb, d.secondary ? "1" : "0", nullptr);
    kpi_IORegistryEntry_setPropStr(mfb, "IOName", d.secondary ? "display1" : "display0");
    kpi_IORegistryEntry_setPropStr(mfb, "IOClass", "MalumPi5MobileFramebuffer");
    kpi_IORegistryEntry_setPropStr(mfb, "IOUserClientClass", kFramebufferClientName);
    const char *uuid =
        d.secondary ? "52415659-4E50-4935-4449-53504C415931" : "52415659-4E50-4935-4449-53504C415930";
    kpi_IORegistryEntry_setPropStr(mfb, "IOMFBUUID", uuid);
    kpi_IORegistryEntry_setPropStr(mfb, "DisplayContainerID", uuid);
    // On 26B131 a nonzero "primary" selects secondary internal panel settings.
    // Both HDMI ports are external. Their UUIDs and DisplayIDs distinguish them.
    kpi_IORegistryEntry_setPropU64(mfb, "primary", 0u, 32u);
    kpi_IORegistryEntry_setPropBool(mfb, "external", true);
    kpi_IORegistryEntry_setPropBool(mfb, "dfr", false);
    kpi_IORegistryEntry_setPropBool(mfb, "AppleTV", false);
    kpi_IORegistryEntry_setPropBool(mfb, "NormalModeActive", true);
    // QuartzCore composites into a single BGRA8 scanout surface.
    kpi_IORegistryEntry_setPropBool(mfb, "IOMFBRGBMultiPlaneSupportKey", false);
    // 26B131 QuartzCore reads CursorPlane as a layer index on virtual
    // displays. Reserve one plane for it without splitting desktop content.
    kpi_IORegistryEntry_setPropU64(mfb, "CursorPlane", cursor::layer, 32u);
    if (auto *layers = kpi_OSDictionary_withCapacity(2u)) {
        dict_set_u32(layers, "FullFrameRequired", 0u);
        dict_set_u32(layers, "MaxNumLayers", 2u);
        kpi_IORegistryEntry_setPropObj(mfb, "IOMFBNumLayers", reinterpret_cast<OSObject *>(layers));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(layers));
    }
    kpi_IORegistryEntry_setPropBool(mfb, "MalumDisplayConnected",
                                    __atomic_load_n(&d.digital_out_state, __ATOMIC_ACQUIRE) != 0u);
    publish_mode_properties(d, mfb);

    if (!kpi_IOService_attach(mfb, prov)) {
        d.mfb_instance = nullptr;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mfb));
        return false;
    }
    if (!kpi_IOService_start(mfb, prov)) {
        kpi_IOService_detach(mfb, prov);
        d.mfb_instance = nullptr;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mfb));
        return false;
    }
    d.mfb_display_id = static_cast<uint32_t>(kpi_IORegistryEntry_getRegistryEntryID(mfb));
    if (d.mfb_display_id == 0u) d.mfb_display_id = 1u;
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayID", d.mfb_display_id, 32u);
    klog("[malum:display] HDMI%u framebuffer %ux%u modes=%u stride=%u display-id=%u pa=0x%llx\n", d.port,
         d.fb.width, d.fb.height, d.mode_count, d.fb.stride, d.mfb_display_id,
         static_cast<unsigned long long>(d.fb.phys_addr));
    return true;
}

void register_mobile_framebuffer(IOService *prov) noexcept {
    if (g_primary.mfb_instance || !prov || !g_primary.fb_md) return;
    const int krc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
    const bool has_mfb =
        (krc == 0) &&
        (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOMobileFramebufferLegacy) != 0ULL);
    klog("[malum:display] OSKextLoadKextWithIdentifier(IOMobileGraphicsFamily) rc=0x%x has_mfbl=%u\n", krc,
         has_mfb ? 1u : 0u);
    if (!has_mfb) return;

    if (!g_primary.fb_lock) g_primary.fb_lock = kpi_IOLockAlloc();
    if (!g_primary.fb_lock) return;
    g_primary.fb_map = kpi_IOMemoryDescriptor_map(g_primary.fb_md, 0u);
    if (g_primary.fb_map) {
        g_primary.fb_pixels =
            reinterpret_cast<uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(g_primary.fb_map));
    }

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    /* Insert intermediate AppleCLCD2 MetaClass (zero collisions in vma2_arm64.img) so
     * SPDisplaysReporter's IOObjectConformsTo(entry, "AppleCLCD2") matches our IOMFB node. */
    const bool ok =
        g_mfb_uc_meta.init(kFramebufferClientName, &kpi_gMetaClass_IOUserClient, kUcInstanceSize,
                           alloc_null) &&
        g_clcd2_meta.init("AppleCLCD2", &kpi_gMetaClass_IOMobileFramebufferLegacy, kMfbInstanceSize,
                          alloc_null) &&
        g_mfb_meta.init("MalumPi5MobileFramebuffer", g_clcd2_meta.as_meta(), kMfbInstanceSize, alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return;

    g_mfb_uc_vptr = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    g_mfb_vptr =
        clone_vtable(kpi_vtable_IOMobileFramebufferLegacy, kpi::kVtableSlotsIOMobileFramebufferLegacy);
    if (!g_mfb_uc_vptr || !g_mfb_vptr) return;

    g_mfb_uc_base_dtor = reinterpret_cast<DtorFn>(g_mfb_uc_vptr[kpi::kSlotDtorD1]);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotDtorD1, mfb_uc_dtor_d1);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotDtorD0, mfb_uc_dtor_d0);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotGetMetaClass, mfb_uc_getMetaClass);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCInitWithTask4, mfb_uc_initWithTask4);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCClientClose, mfb_uc_clientClose);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCExternalMethod, mfb_uc_externalMethod);
    g_notify_lock = kpi_IOLockAlloc();
    if (g_notify_lock) {
        set_vslot(g_mfb_uc_vptr, kpi::kSlotUCRegisterNotificationPort, mfb_uc_registerNotificationPort);
    }

    set_vslot(g_mfb_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_mfb_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_mfb_vptr, kpi::kSlotGetMetaClass, mfb_getMetaClass);
    set_vslot(g_mfb_vptr, kpi::kSlotNewUserClient5, mfb_newUserClient5);
    set_vslot(g_mfb_vptr, kpi::kSlotNewUserClient4, mfb_newUserClient4);
    set_vslot(g_mfb_vptr, kpi::kSlotMfbDisplayWidth, mfb_display_width);
    set_vslot(g_mfb_vptr, kpi::kSlotMfbDisplayHeight, mfb_display_height);
    set_vslot(g_mfb_vptr, kpi::kSlotMfbGetDisplaySize, mfb_get_display_size);
    set_vslot(g_mfb_vptr, kpi::kSlotMfbGetFramebufferId, mfb_get_framebuffer_id);

    g_dual_lock = kpi_IOLockAlloc();
    g_primary.mode_lock = kpi_IOLockAlloc();
    g_secondary.mode_lock = kpi_IOLockAlloc();
    if (create_mobile_framebuffer(g_primary, prov)) {
        kpi_IOService_registerService(static_cast<IOService *>(g_primary.mfb_instance), 0u);
    }
}

} // namespace

void start_hotplug_monitor(uint32_t mode_arg, bool edid_from_ddc, uint32_t ddc_port,
                           bool firmware_port_known) noexcept;

namespace {

constexpr uint32_t kHvsListAddressMask = 0xfffu;
constexpr uint32_t kHvsAxisMask = 0x1fffu;

struct HvsChannelSnapshot {
    uint32_t ctrl, head, status, list;

    bool enabled() const noexcept { return (ctrl & (1u << 31)) != 0u; }
    bool running() const noexcept { return enabled() && ((status >> 13) & 3u) >= 2u; }
};

HvsChannelSnapshot c0_channel_snapshot(uint32_t channel) noexcept {
    const uint32_t regs = channel * 0x20u;
    return {g_hvs.rd32(0x30u + regs), g_hvs.rd32(0x3cu + regs) & kHvsListAddressMask,
            g_hvs.rd32(0x44u + regs), g_hvs.rd32(0x48u + regs) & kHvsListAddressMask};
}

// The same snapshot through the revision-aware accessors (C0 or D0).
HvsChannelSnapshot hvs_channel_snapshot(uint32_t channel) noexcept {
    return {g_hvs.rd32(hvs_ctrl0_reg(channel)), g_hvs.rd32(hvs_lptrs_reg(channel)) & kHvsListAddressMask,
            g_hvs.rd32(hvs_status_reg(channel)), g_hvs.rd32(hvs_dl_reg(channel)) & kHvsListAddressMask};
}

bool read_c0_linear_plane(uint32_t channel, uint32_t list, HvsPlane &plane, uint32_t &ctl0) noexcept {
    // C0 single-plane, linear, unscaled RGBA8888. Source size is word 3,
    // address words 5 and 6, and the optional pitch field is in word 7.
    constexpr uint32_t kEnd = 1u << 31;
    constexpr uint32_t kValid = 1u << 30;
    constexpr uint32_t kAddressModeMask = 7u << 20;
    constexpr uint32_t kUnity = 1u << 15;
    constexpr uint32_t kPixelFormatMask = 0x1fu;
    constexpr uint32_t kRgba8888 = 7u;
    constexpr uint32_t kFirstPlaneWords = 8u;
    if (list + kFirstPlaneWords > kHvsListAddressMask + 1u) return false;

    const uint32_t base = kHvs6DlistOff + list * sizeof(uint32_t);
    ctl0 = g_hvs.rd32(base);
    const uint32_t next = (ctl0 >> 24) & 0x3fu;
    if ((ctl0 & (kEnd | kValid | kAddressModeMask | kUnity | kPixelFormatMask)) !=
            (kValid | kUnity | kRgba8888) ||
        next < kFirstPlaneWords)
        return false;

    const uint32_t size = g_hvs.rd32(base + 3u * sizeof(uint32_t));
    const uint32_t ptr0 = g_hvs.rd32(base + 5u * sizeof(uint32_t));
    const uint32_t ptr1 = g_hvs.rd32(base + 6u * sizeof(uint32_t));
    const uint32_t pitch = g_hvs.rd32(base + 7u * sizeof(uint32_t)) & kScanoutPitchMask;
    if (c0_channel_snapshot(channel).list != list || g_hvs.rd32(base) != ctl0) return false;
    plane = {(static_cast<uint64_t>(ptr0 & 0xffu) << 32) | ptr1, (size & kHvsAxisMask) + 1u,
             ((size >> 16) & kHvsAxisMask) + 1u, pitch};
    return true;
}

BootHdmiScanout g_boot_scanouts[2]{};
bool g_boot_scanouts_valid = false;

void capture_boot_hdmi_scanouts(uint32_t primary_port) noexcept {
    if (!g_primary.fb_is_firmware || g_display_count != 2u || primary_port >= 2u ||
        (!g_hvs.valid() && !g_hvs.map(kHvs6PhysBase, kHvs6MmioSize)) || (g_hvs.rd32(0u) & 0xffu) != 0x53u)
        return;

    BootHdmiScanout scanouts[2];
    mem_zero(scanouts, sizeof(scanouts));
    for (uint32_t index = 0; index < 2; ++index) {
        uint32_t id = 0;
        mbox::DisplaySettings mode{};
        if (!mbox::get_display_id(index, id) || !mbox::get_display_settings(index, mode)) {
            klog("[malum:disp] Boot scanout: firmware metadata unavailable for index %u\n", index);
            return;
        }
        const int port = hotplug::hdmi_port_for_display_id(id);
        if (port < 0 || scanouts[port].firmware_id != 0u) {
            klog("[malum:disp] Boot scanout: unexpected firmware index %u ID=%u\n", index, id);
            return;
        }

        // BCM2712 routes HDMI0 through HVS channel 0 and HDMI1 through 1.
        const uint32_t channel = static_cast<uint32_t>(port);
        const auto snapshot = c0_channel_snapshot(channel);
        HvsPlane plane{};
        uint32_t ctl0 = 0;
        if (!snapshot.running() || !read_c0_linear_plane(channel, snapshot.list, plane, ctl0) ||
            !firmware_scanout_desc<kHostPageSize>(mode, plane, scanouts[port].fb)) {
            klog("[malum:disp] Boot scanout HDMI%u: no matching linear plane (status=0x%x, ctl0=0x%x)\n",
                 channel, snapshot.status, ctl0);
            return;
        }
        scanouts[port].firmware_index = index;
        scanouts[port].firmware_id = id;
    }

    const auto &primary = scanouts[primary_port];
    if (primary.firmware_index != 0u || primary.fb.phys_addr != g_primary.fb.phys_addr ||
        primary.fb.width != g_primary.fb.width || primary.fb.height != g_primary.fb.height ||
        primary.fb.stride != g_primary.fb.stride) {
        klog("[malum:disp] Boot scanout HDMI%u does not match the boot console buffer\n", primary_port);
        return;
    }
    if (!firmware_scanouts_disjoint<kHostPageSize>(scanouts[0].fb, scanouts[1].fb)) {
        klog("[malum:disp] Boot scanout HDMI0 and HDMI1 overlap\n");
        return;
    }
    mem_copy(g_boot_scanouts, scanouts, sizeof(g_boot_scanouts));
    __atomic_store_n(&g_boot_scanouts_valid, true, __ATOMIC_RELEASE);
}

} // namespace

/* No monitor at the start: 1920x1080 in the buffer the first monitor will use, in place of the 1024x768
 * from the packer. An add-on GPU can show it, and nothing scans it out here. */
[[gnu::cold]] static void offscreen_desktop(DisplayState &d) noexcept {
    constexpr uint32_t kWidth = 1920u, kHeight = 1080u, kStride = kWidth * 4u;
    auto *old = d.fb_md;
    d.fb_md = reinterpret_cast<IOMemoryDescriptor *>(g_kms_fb0.desc);
    kpi_OSObject_retain(reinterpret_cast<const OSObject *>(d.fb_md));
    if (old) kpi_OSObject_release(reinterpret_cast<const OSObject *>(old));
    d.fb = {g_kms_fb0.phys, kWidth, kHeight, kStride, static_cast<uint32_t>(g_kms_fb0.size_bytes)};
    d.fb_pixels = reinterpret_cast<uint8_t *>(g_kms_fb0.uncached_va);
    d.fb_frame_bytes = kStride * kHeight;
    d.offscreen = true;
    klog("[malum:disp] no monitor: %ux%u desktop for an add-on at pa=0x%llx\n", kWidth, kHeight,
         static_cast<unsigned long long>(d.fb.phys_addr));
}

bool boot_hdmi_scanout(uint32_t port, BootHdmiScanout &out) noexcept {
    if (port >= 2u || !__atomic_load_n(&g_boot_scanouts_valid, __ATOMIC_ACQUIRE)) return false;
    out = g_boot_scanouts[port];
    return true;
}

[[gnu::cold, clang::minsize]] static void log_hdmi_topology() noexcept {
    uint32_t enabled = 0u;
    if (!kpi_PE_parse_boot_argn("pi5_hdmi_probe", &enabled, sizeof(enabled)) || enabled != 1u) return;

    for (uint32_t port = 0; port < 2u; ++port) {
        uint8_t raw[mbox::kEdidMaxBytes];
        uint32_t status = 0u;
        uint32_t len = 0u;
        mbox::EdidMode mode;
        const auto probe = mbox::probe_ddc(port, raw, &status);
        if (probe == mbox::DdcProbe::kEdid && mbox::read_ddc_edid_on_port(port, raw, &len) &&
            mbox::parse_edid_full(raw, len, mode)) {
            klog("[malum:hdmi-probe] HDMI%u EDID: %s 0x%04x '%s' %ux%u @ %u mHz (%u bytes)\n", port,
                 mode.manufacturer, mode.product_id, mode.monitor_name, mode.width, mode.height,
                 mode.refresh_mhz, len);
        } else {
            klog("[malum:hdmi-probe] HDMI%u: full EDID unavailable (probe=%u DDC status=0x%x)\n", port,
                 static_cast<uint32_t>(probe), status);
        }
    }

    uint32_t count = 0u;
    if (mbox::query_display_count(count)) {
        klog("[malum:hdmi-probe] firmware display count=%u\n", count);
        for (uint32_t index = 0; index < count && index < 2u; ++index) {
            uint32_t id = 0u;
            if (mbox::get_display_id(index, id)) {
                klog("[malum:hdmi-probe] firmware display %u ID=%u\n", index, id);
            } else {
                klog("[malum:hdmi-probe] firmware display %u ID unavailable\n", index);
            }
            mbox::DisplaySettings settings{};
            if (mbox::get_display_settings(index, settings)) {
                klog("[malum:hdmi-probe] firmware display %u: %ux%u virtual=%ux%u pitch=%u depth=%u\n", index,
                     settings.width, settings.height, settings.virtual_width, settings.virtual_height,
                     settings.pitch, settings.depth);
            } else {
                klog("[malum:hdmi-probe] firmware display %u settings unavailable\n", index);
            }
        }
    } else {
        klog("[malum:hdmi-probe] firmware display count unavailable\n");
    }

    if (!g_hvs.valid() && !g_hvs.map(kHvs6PhysBase, kHvs6MmioSize)) return;
    const uint32_t version = g_hvs.rd32(0u) & 0xffu;
    if (version != 0x53u) {
        klog("[malum:hdmi-probe] HVS revision=0x%x, C0 channel probe unavailable\n", version);
        return;
    }
    for (uint32_t channel = 0; channel < 3u; ++channel) {
        if (g_secondary.fb_dram && channel == g_secondary.port) continue;
        const auto snapshot = c0_channel_snapshot(channel);
        const uint32_t width = snapshot.enabled() ? ((snapshot.ctrl >> 16) & kHvsAxisMask) + 1u : 0u;
        const uint32_t height = snapshot.enabled() ? (snapshot.ctrl & kHvsAxisMask) + 1u : 0u;
        klog("[malum:hdmi-probe] HVS C0 ch%u: ctrl=0x%08x status=0x%08x %ux%u head=0x%x list=0x%x\n", channel,
             snapshot.ctrl, snapshot.status, width, height, snapshot.head, snapshot.list);
        if (!snapshot.enabled()) continue;

        HvsPlane plane{};
        uint32_t ctl0 = 0u;
        if (!read_c0_linear_plane(channel, snapshot.list, plane, ctl0)) {
            klog("[malum:hdmi-probe] HVS C0 ch%u: first plane layout unavailable (ctl0=0x%08x)\n", channel,
                 ctl0);
            continue;
        }
        klog("[malum:hdmi-probe] HVS C0 ch%u first plane: addr=0x%llx %ux%u pitch=%u ctl0=0x%08x\n", channel,
             static_cast<unsigned long long>(plane.address), plane.width, plane.height, plane.pitch, ctl0);
    }
}

bool hdr_wanted() noexcept {
    return g_hdr;
}

bool register_display() noexcept {
    // The 26B131 desktop also uses display-directed swaps with a single active sink.
    uint32_t dual_en = 1u;
    (void)kpi_PE_parse_boot_argn("malum_dual_hdmi", &dual_en, sizeof(dual_en));
    uint32_t two_direct = 0u;
    (void)kpi_PE_parse_boot_argn("malum_dual_direct", &two_direct, sizeof(two_direct));
    g_two_direct = two_direct != 0u;
    const char *const sources[] = {kpi_PE_boot_args(), bootdev::firmware_cmdline()};
    for (const char *args : sources)
        if (const unsigned n = ring::digit_arg(args, "malum_hdr=", '1', '3')) {
            g_hdr = n != 2u;
            g_hdr_ten_bits = n == 3u;
        }
    if (g_boot_fb) return true;

    IOService *resources = kpi_IOService_getResourceService();
    g_display_count = mbox::get_num_displays();
    log_hdmi_topology();
    uint32_t firmware_id = 0u;
    const int firmware_port =
        mbox::get_display_id(0u, firmware_id) ? hotplug::hdmi_port_for_display_id(firmware_id) : -1;
    const bool firmware_port_known = firmware_port >= 0;
    uint32_t ddc_port = firmware_port_known ? static_cast<uint32_t>(firmware_port) : 0u;
    uint32_t ddc_attempts = 0u;
    if (firmware_port_known) {
        klog("[malum:disp] boot display index 0 ID=%u -> DDC%u\n", firmware_id, ddc_port);
    }
    const bool ddc_read =
        firmware_port_known
            ? mbox::read_ddc_edid_on_port(ddc_port, g_primary.edid_raw, &g_primary.edid_len, &ddc_attempts)
            : mbox::read_ddc_edid(g_primary.edid_raw, &g_primary.edid_len, &ddc_port, &ddc_attempts);
    const char *edid_src = "none";
    if (ddc_read && mbox::parse_edid_full(g_primary.edid_raw, g_primary.edid_len, g_primary.edid_mode)) {
        g_primary.has_edid = true;
        edid_src = (ddc_port == 0u) ? "ddc0" : "ddc1";
    } else if (mbox::get_edid_block(0u, g_primary.edid_raw) &&
               mbox::parse_edid_full(g_primary.edid_raw, 128u, g_primary.edid_mode)) {
        g_primary.edid_len = 128u;
        g_primary.has_edid = true;
        edid_src = "mbox";
    }
    if (g_primary.has_edid) {
        klog("[malum:disp] EDID (%s, %uB, attempts=%u): mfg=%s pid=0x%04x name='%s' native=%ux%u@%u.%03uHz "
             "(%ux%u cm) timings=%u displays=%u\n",
             edid_src, g_primary.edid_len, ddc_attempts, g_primary.edid_mode.manufacturer,
             g_primary.edid_mode.product_id,
             g_primary.edid_mode.monitor_name[0] ? g_primary.edid_mode.monitor_name : "HDMI",
             g_primary.edid_mode.width, g_primary.edid_mode.height, g_primary.edid_mode.refresh_mhz / 1000u,
             g_primary.edid_mode.refresh_mhz % 1000u, g_primary.edid_mode.width_cm,
             g_primary.edid_mode.height_cm, g_primary.edid_mode.timing_count, g_display_count);
    } else {
        klog("[malum:disp] EDID unavailable via DDC0/DDC1 (attempts=%u) or mailbox, displays=%u\n",
             ddc_attempts, g_display_count);
    }

    IOService *platform = kpi_IOService_getPlatform();
    if (!platform) {
        klog("[malum:display] IOService::getPlatform() returned null\n");
        return false;
    }

    PE_Video vid{};
    const IOReturn kr = kpi_IOPlatformExpert_getConsoleInfo(platform, &vid);

    /* Choose boot resolution: pi5_res=WxH > EDID preferred > VC 0x00040003 > Stage-1 PE_Video > 1920x1080 */
    uint32_t req_w = 1920u, req_h = 1080u;
    uint32_t boot_w = 0u, boot_h = 0u;
    uint32_t phys_w = 0u, phys_h = 0u;
    const bool has_boot_res = parse_boot_res_arg(boot_w, boot_h);
    if (has_boot_res) {
        req_w = boot_w;
        req_h = boot_h;
    } else if (g_primary.has_edid && g_primary.edid_mode.width >= 640u &&
               g_primary.edid_mode.width <= 3840u && g_primary.edid_mode.height >= 480u &&
               g_primary.edid_mode.height <= 2160u) {
        req_w = g_primary.edid_mode.width;
        req_h = g_primary.edid_mode.height;
    } else if (kr == kIOReturnSuccess && vid.v_baseAddr != 0ul && vid.v_baseAddr < 0x40000000ul &&
               vid.v_width >= 1024ul && vid.v_width <= 3840ul && vid.v_height >= 720ul &&
               vid.v_height <= 2160ul && vid.v_depth == 32ul && vid.v_rowBytes >= vid.v_width * 4ul) {
        req_w = static_cast<uint32_t>(vid.v_width);
        req_h = static_cast<uint32_t>(vid.v_height);
    } else if (mbox::get_physical_wh(&phys_w, &phys_h) && phys_w >= 640u && phys_w <= 3840u &&
               phys_h >= 480u && phys_h <= 2160u) {
        req_w = phys_w;
        req_h = phys_h;
    } else if (kr == kIOReturnSuccess && vid.v_baseAddr != 0ul && vid.v_baseAddr < 0x40000000ul &&
               vid.v_width >= 640ul && vid.v_width <= 3840ul && vid.v_height >= 480ul &&
               vid.v_height <= 2160ul) {
        req_w = static_cast<uint32_t>(vid.v_width);
        req_h = static_cast<uint32_t>(vid.v_height);
    }

    const bool stage1_valid =
        (kr == kIOReturnSuccess && vid.v_baseAddr != 0ul && vid.v_baseAddr < 0x40000000ul &&
         vid.v_width >= 640ul && vid.v_height >= 480ul && vid.v_depth == 32ul &&
         vid.v_rowBytes >= vid.v_width * 4ul);
    const bool stage1_matches = stage1_valid && ((vid.v_width == req_w && vid.v_height == req_h) ||
                                                 g_display_count >= 2u || hdmi_kms::is_supported());

    mbox::FramebufferInfo fbi{};
    if (stage1_matches) {
        g_primary.fb_frame_bytes = static_cast<uint32_t>(vid.v_rowBytes * vid.v_height);
        g_primary.fb_double_buffered = false;
        g_primary.fb_back_idx = 0u;
        g_primary.fb_is_firmware = true;
        klog("[malum:display] Adopted Stage-1 VideoCore HDMI FB: pa=0x%lx %lux%lu stride=%lu bpp=%lu\n",
             vid.v_baseAddr, vid.v_width, vid.v_height, vid.v_rowBytes, vid.v_depth);
    } else if (alloc_vc_fb_safe(req_w, req_h, fbi) ||
               ((req_w != 1920u || req_h != 1080u) && alloc_vc_fb_safe(1920u, 1080u, fbi)) ||
               alloc_vc_fb_safe(1024u, 768u, fbi)) {
        mem_zero(&vid, sizeof(vid));
        vid.v_baseAddr = static_cast<unsigned long>(fbi.phys_addr);
        vid.v_rowBytes = static_cast<unsigned long>(fbi.pitch);
        vid.v_width = static_cast<unsigned long>(fbi.width);
        vid.v_height = static_cast<unsigned long>(fbi.height);
        vid.v_depth = static_cast<unsigned long>(fbi.depth);
        vid.v_display = 1ul; /* kPEGraphicsMode */
        vid.v_length = static_cast<unsigned long>(fbi.size);
        // After VM startup XNU initialize_screen() takes bit 0 to mean "physical address";
        // an untagged one is used as a kernel virtual address. Keep vid untagged for the
        // I/O memory descriptor below.
        auto console = vid;
        console.v_baseAddr |= 1ul;
        kpi_IOPlatformExpert_setConsoleInfo(platform, &console, kPEGraphicsMode);
        g_primary.fb_frame_bytes = fbi.pitch * fbi.height;
        g_primary.fb_double_buffered =
            (fbi.virtual_height >= fbi.height * 2u) && (fbi.size >= g_primary.fb_frame_bytes * 2u);
        g_primary.fb_back_idx = g_primary.fb_double_buffered ? 1u : 0u;
        g_primary.fb_is_firmware = true;
        klog("[malum:display] VideoCore HDMI FB allocated: pa=0x%llx %ux%u (vh=%u dbl=%u) stride=%u bpp=%u "
             "sz=%u\n",
             static_cast<unsigned long long>(fbi.phys_addr), fbi.width, fbi.height, fbi.virtual_height,
             g_primary.fb_double_buffered ? 1u : 0u, fbi.pitch, fbi.depth, fbi.size);
    } else if (kr == kIOReturnSuccess && vid.v_baseAddr != 0ul && vid.v_width != 0ul && vid.v_height != 0ul) {
        g_primary.fb_frame_bytes = static_cast<uint32_t>(vid.v_rowBytes * vid.v_height);
        g_primary.fb_double_buffered = false;
        g_primary.fb_back_idx = 0u;
        klog("[malum:display] Headless fallback FB active: pa=0x%lx %lux%lu stride=%lu depth=%lu\n",
             vid.v_baseAddr, vid.v_width, vid.v_height, vid.v_rowBytes, vid.v_depth);
    } else {
        klog("[malum:display] No VideoCore HDMI or fallback framebuffer available\n");
        return false;
    }

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!g_prov_meta.init("MalumPi5Display", &kpi_gMetaClass_IOService, kProvInstanceSize, alloc_null)) {
        if (mod) kpi_OSMetaClass_postModLoad(mod);
        klog("[malum:display] failed to init MalumPi5Display OSMetaClass\n");
        return false;
    }
    if (mod) kpi_OSMetaClass_postModLoad(mod);

    g_prov_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_prov_instance = kpi_IOMallocData(kProvInstanceSize);
    if (!g_prov_vptr || !g_prov_instance) return false;

    mem_zero(g_prov_instance, kProvInstanceSize);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotGetMetaClass, prov_getMetaClass);

    auto *prov = static_cast<IOService *>(g_prov_instance);
    kpi_IOService_ctor(prov, g_prov_meta.as_meta());
    install_vptr(prov, g_prov_vptr);
    kpi_OSMetaClass_instanceConstructed(g_prov_meta.as_meta());

    if (!kpi_IOService_init(prov, nullptr)) {
        g_prov_instance = nullptr;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(prov));
        return false;
    }
    kpi_IORegistryEntry_setName(prov, "MalumPi5Display", nullptr);
    kpi_IORegistryEntry_setPropStr(prov, "IOClass", "MalumPi5Display");
    kpi_IORegistryEntry_setPropStr(prov, "device_type", "display");
    kpi_IORegistryEntry_setPropU64(prov, "AAPL,boot-display", 1ULL, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "width", vid.v_width, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "height", vid.v_height, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "stride", vid.v_rowBytes, 32u);

    const bool attached = resources && kpi_IOService_attach(prov, resources);
    if (!attached || !kpi_IOService_start(prov, resources)) {
        if (attached) kpi_IOService_detach(prov, resources);
        g_prov_instance = nullptr;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(prov));
        return false;
    }
    kpi_IOService_registerService(prov, 0u);

    g_primary.fb.phys_addr = static_cast<uint64_t>(vid.v_baseAddr);
    g_primary.fb.width = static_cast<uint32_t>(vid.v_width);
    g_primary.fb.height = static_cast<uint32_t>(vid.v_height);
    g_primary.fb.stride = static_cast<uint32_t>(vid.v_rowBytes);
    g_primary.fb.size = static_cast<uint32_t>(vid.v_length ? vid.v_length : (vid.v_rowBytes * vid.v_height));
    g_primary.fb_md = kpi_IOMemoryDescriptor_withPhysicalAddress(g_primary.fb.phys_addr, g_primary.fb.size,
                                                                 kIODirectionInOut);

    g_primary.port = ddc_port;
    g_primary.firmware_index = 0u;
    if (firmware_port_known) capture_boot_hdmi_scanouts(static_cast<uint32_t>(firmware_port));
    /* Without a mode setter the kext cannot light a port itself, so the desktop must go where a
     * monitor is. If the firmware's display 0 has none (forced hot-plug, no EDID) but the other
     * port scans out a firmware buffer to a monitor that answers DDC, make that port primary and
     * move the console there. The monitor-less port then has no EDID and is not registered. */
    BootHdmiScanout other;
    if (firmware_port_known && !g_primary.has_edid && !hdmi_kms::is_supported() &&
        boot_hdmi_scanout(ddc_port ^ 1u, other) && other.fb.stride * other.fb.height <= other.fb.size &&
        mbox::read_ddc_edid_on_port(ddc_port ^ 1u, g_primary.edid_raw, &g_primary.edid_len) &&
        mbox::parse_edid_full(g_primary.edid_raw, g_primary.edid_len, g_primary.edid_mode)) {
        if (IOMemoryDescriptor *md = kpi_IOMemoryDescriptor_withPhysicalAddress(
                other.fb.phys_addr, other.fb.size, kIODirectionInOut)) {
            if (g_primary.fb_md) kpi_OSObject_release(reinterpret_cast<const OSObject *>(g_primary.fb_md));
            g_primary.fb_md = md;
            g_primary.fb = other.fb;
            g_primary.fb_frame_bytes = other.fb.stride * other.fb.height;
            g_primary.fb_double_buffered = false;
            g_primary.fb_back_idx = 0u;
            g_primary.has_edid = true;
            ddc_port ^= 1u;
            g_primary.port = ddc_port;
            g_primary.firmware_index = other.firmware_index;
            edid_src = ddc_port ? "ddc1" : "ddc0";
            mem_zero(&vid, sizeof(vid));
            vid.v_baseAddr = static_cast<unsigned long>(other.fb.phys_addr);
            vid.v_rowBytes = other.fb.stride;
            vid.v_width = other.fb.width;
            vid.v_height = other.fb.height;
            vid.v_depth = 32ul;
            vid.v_display = 1ul;
            vid.v_length = other.fb.size;
            auto console = vid; // physical address after VM startup: bit 0 set
            console.v_baseAddr |= 1ul;
            kpi_IOPlatformExpert_setConsoleInfo(platform, &console, kPEGraphicsMode);
            kpi_IORegistryEntry_setPropU64(prov, "width", vid.v_width, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "height", vid.v_height, 32u);
            kpi_IORegistryEntry_setPropU64(prov, "stride", vid.v_rowBytes, 32u);
            klog("[malum:disp] firmware display 0 has no monitor: desktop on HDMI%u '%s' %ux%u pa=0x%llx\n",
                 ddc_port, g_primary.edid_mode.monitor_name[0] ? g_primary.edid_mode.monitor_name : "HDMI",
                 other.fb.width, other.fb.height, static_cast<unsigned long long>(other.fb.phys_addr));
        }
    }
    BootHdmiScanout secondary;
    if (firmware_port_known && boot_hdmi_scanout(ddc_port ^ 1u, secondary)) {
        auto &d = g_secondary;
        d.port = ddc_port ^ 1u;
        d.firmware_index = secondary.firmware_index;
        d.secondary = true;
        d.fixed_timing = true;
        d.fb = secondary.fb;
        d.fb_frame_bytes = d.fb.size;
        d.has_edid = mbox::read_ddc_edid_on_port(d.port, d.edid_raw, &d.edid_len) &&
                     mbox::parse_edid_full(d.edid_raw, d.edid_len, d.edid_mode);
        g_secondary_prepared = d.has_edid;
    } else if (hdmi_kms::is_supported()) {
        if (dual_en == 1u) {
            auto &d = g_secondary;
            const uint32_t sec_port = ddc_port ^ 1u;
            d.port = sec_port;
            d.firmware_index = 1u;
            d.secondary = true;
            d.fixed_timing = false;
            d.fb_dram = true;
            if (mbox::read_ddc_edid_on_port(sec_port, d.edid_raw, &d.edid_len) &&
                mbox::parse_edid_full(d.edid_raw, d.edid_len, d.edid_mode) && d.edid_mode.timing_count > 0u) {
                d.has_edid = true;
                d.digital_out_state = 1u;
                g_secondary_prepared = true;
                klog("[malum:disp] Native KMS dual display detected on DDC%u: '%s' %ux%u@%u.%03uHz\n",
                     sec_port, d.edid_mode.monitor_name[0] ? d.edid_mode.monitor_name : "HDMI",
                     d.edid_mode.width, d.edid_mode.height, d.edid_mode.refresh_mhz / 1000u,
                     d.edid_mode.refresh_mhz % 1000u);
            } else {
                /* Always register HDMI0 + HDMI1 as independent IOMFB outputs when malum_dual_hdmi=1
                 * (matching Mac mini external ports) so plugging a 2nd monitor after a single-display
                 * or headless boot lights it up live without rebooting. */
                d.has_edid = false;
                d.digital_out_state = 0u;
                d.kms_active = false;
                g_secondary_prepared = true;
                klog("[malum:disp] Native KMS secondary port HDMI%u armed for live hot-plug (standby)\n",
                     sec_port);
            }
        }
    }
    for (uint32_t port = 0; port < 2u; ++port) {
        BootHdmiScanout scanout;
        if (!boot_hdmi_scanout(port, scanout)) continue;
        klog("[malum:disp] Boot scanout HDMI%u: firmware index=%u ID=%u pa=0x%llx %ux%u stride=%u bytes=%u\n",
             port, scanout.firmware_index, scanout.firmware_id,
             static_cast<unsigned long long>(scanout.fb.phys_addr), scanout.fb.width, scanout.fb.height,
             scanout.fb.stride, scanout.fb.size);
    }

    /* Pre-allocate contiguous XNU DRAM scanout buffers while early-boot RAM is unfragmented,
     * so runtime switches to 2560x2160 PBP / 3840x2160 4K60 or late hot-plugging a 2nd display
     * never fail contiguous DMA allocation after macOS has been running. */
    if (hdmi_kms::is_supported()) {
        constexpr uint32_t kMaxKmsFbBytes = 4096u * 2160u * 4u; /* 33.75 MiB */
        constexpr uint32_t kPbpKmsFbBytes = 2560u * 2160u * 4u; /* 21.09 MiB */
        if (!g_kms_fb0.valid()) {
            if (!g_kms_fb0.alloc_scanout(kMaxKmsFbBytes, 65536u))
                (void)g_kms_fb0.alloc_scanout(kPbpKmsFbBytes, 65536u);
            if (g_kms_fb0.valid()) {
                klog("[malum:kms] Pre-allocated contiguous DRAM fb0: pa=0x%llx size=%lu bytes\n",
                     static_cast<unsigned long long>(g_kms_fb0.phys),
                     static_cast<unsigned long>(g_kms_fb0.size_bytes));
            }
        }
        if (g_secondary_prepared) {
            if (!g_kms_fb1.valid()) {
                if (!g_kms_fb1.alloc_scanout(kMaxKmsFbBytes, 65536u))
                    (void)g_kms_fb1.alloc_scanout(kPbpKmsFbBytes, 65536u);
            }
            if (!g_primary.scan1.valid()) {
                if (!g_primary.scan1.alloc_scanout(kMaxKmsFbBytes, 65536u))
                    (void)g_primary.scan1.alloc_scanout(kPbpKmsFbBytes, 65536u);
            }
            if (!g_secondary.scan1.valid()) {
                if (!g_secondary.scan1.alloc_scanout(kMaxKmsFbBytes, 65536u))
                    (void)g_secondary.scan1.alloc_scanout(kPbpKmsFbBytes, 65536u);
            }
            if (!g_secondary.has_edid) {
                if (g_kms_fb1.valid()) {
                    constexpr uint32_t kStandbyW = 1920u;
                    constexpr uint32_t kStandbyH = 1080u;
                    constexpr uint32_t kStandbyStride = kStandbyW * 4u;
                    g_secondary.fb = {g_kms_fb1.phys, kStandbyW, kStandbyH, kStandbyStride,
                                      static_cast<uint32_t>(g_kms_fb1.size_bytes)};
                    g_secondary.fb_pixels = reinterpret_cast<uint8_t *>(g_kms_fb1.uncached_va);
                    g_secondary.fb_frame_bytes = kStandbyStride * kStandbyH;
                    g_secondary.fb_md = reinterpret_cast<IOMemoryDescriptor *>(g_kms_fb1.desc);
                    kpi_OSObject_retain(reinterpret_cast<const OSObject *>(g_secondary.fb_md));
                    g_secondary.fb_is_firmware = true;
                    g_secondary.fb_dram = true;
                    if (!g_secondary.fb_lock) g_secondary.fb_lock = kpi_IOLockAlloc();
                    if (!g_secondary.present_lock) g_secondary.present_lock = kpi_IOLockAlloc();
                } else {
                    g_secondary_prepared = false;
                }
            }
            if (!g_primary.has_edid && g_kms_fb0.valid()) {
                g_primary.fb_dram = true;
                g_primary.kms_active = false;
                if (!g_primary.fb_is_firmware && g_primary.scan1.valid()) {
                    offscreen_desktop(g_primary);
                    mem_zero(&vid, sizeof(vid));
                    vid.v_baseAddr = reinterpret_cast<uintptr_t>(g_primary.fb_pixels); // as for KMS below
                    vid.v_rowBytes = static_cast<unsigned long>(g_primary.fb.stride);
                    vid.v_width = static_cast<unsigned long>(g_primary.fb.width);
                    vid.v_height = static_cast<unsigned long>(g_primary.fb.height);
                    vid.v_depth = 32ul;
                    vid.v_display = 1ul;
                    vid.v_length = g_primary.fb_frame_bytes;
                    kpi_IOPlatformExpert_setConsoleInfo(platform, &vid, kPEGraphicsMode);
                    kpi_IORegistryEntry_setPropU64(prov, "width", vid.v_width, 32u);
                    kpi_IORegistryEntry_setPropU64(prov, "height", vid.v_height, 32u);
                    kpi_IORegistryEntry_setPropU64(prov, "stride", vid.v_rowBytes, 32u);
                }
            }
        }
    }

    /* Native BCM2712 HDMI KMS boot modeset (primary HDMI, and secondary HDMI when dual-display):
     * upgrades each connected display from the bootloader's 1080p cap to its real preferred EDID
     * mode (e.g. 2560x1080, dual 2560x2160 PBP = 5120x2160 5K2K, 3840x2160 4K60, or >60 Hz). */
    const auto second_mode = []() noexcept -> const mbox::EdidTiming * {
        const auto &m = g_secondary.edid_mode;
        for (uint32_t i = 0u; i < m.timing_count; ++i) {
            const auto &t = m.timings[i];
            if (hotplug::can_switch_to((t.flags & mbox::kEdidFlagHasDtd) != 0u, t.pclk_hz, m.scdc_supported))
                return &t;
        }
        return nullptr;
    };
    bool second_stopped = false;
    if (hdmi_kms::is_supported() && g_primary.has_edid && g_primary.edid_mode.timing_count > 0u) {
        mbox::EdidTiming target;
        mem_zero(&target, sizeof(target));
        bool have_target = false;
        if (has_boot_res && !g_secondary_prepared) {
            for (uint32_t i = 0u; i < g_primary.edid_mode.timing_count; ++i) {
                const auto &t = g_primary.edid_mode.timings[i];
                if (t.width == boot_w && t.height == boot_h && (t.flags & mbox::kEdidFlagHasDtd)) {
                    target = t;
                    have_target = true;
                    break;
                }
            }
            if (!have_target) {
                mbox::compute_cvt_rb_timing(boot_w, boot_h, 60u, target);
                have_target = (target.pclk_hz >= 25000000u && target.pclk_hz <= 600000000u);
            }
        } else {
            const auto &pref = g_primary.edid_mode.timings[0];
            if ((pref.flags & mbox::kEdidFlagHasDtd) && pref.pclk_hz >= 25000000u &&
                pref.pclk_hz <= 600000000u) {
                target = pref;
                have_target = true;
            }
        }
        const uint32_t hz_diff =
            (target.refresh_mhz > 60000u) ? (target.refresh_mhz - 60000u) : (60000u - target.refresh_mhz);
        const bool force_dual_kms = g_secondary_prepared;
        const bool need_boot_kms = have_target &&
                                   (force_dual_kms || target.width != g_primary.fb.width ||
                                    target.height != g_primary.fb.height || hz_diff >= 500u) &&
                                   (target.pclk_hz <= 340000000u || g_primary.edid_mode.scdc_supported);
        if (need_boot_kms) {
            /* From Pectin (github.com/Cosmo/pectin, d5d3d779) by Cosmo, MIT: both outputs stop before the
             * first one is taken over from the firmware. */
            BootHdmiScanout running;
            second_stopped = hotplug::stop_second_first(g_secondary_prepared && g_secondary.has_edid &&
                                                            boot_hdmi_scanout(g_secondary.port, running),
                                                        true, second_mode() != nullptr);
            if (second_stopped) {
                klog("[malum:disp] HDMI%u stops until HDMI%u has its mode\n", g_secondary.port,
                     g_primary.port);
                hdmi_kms::disable_port(g_secondary.port);
            }
            if (!g_primary.fb_lock) g_primary.fb_lock = kpi_IOLockAlloc();
            const auto change = stage1_matches ? ModeChange::AdoptStage1 : ModeChange::Boot;
            if (kms_apply_mode(g_primary, target, change)) {
                if (g_boot_scanouts_valid && g_primary.port < 2u) {
                    g_boot_scanouts[g_primary.port].fb = g_primary.fb;
                }
                mem_zero(&vid, sizeof(vid));
                // KMS already has a kernel mapping. An untagged physical address
                // would be treated as a virtual pointer by XNU.
                vid.v_baseAddr = reinterpret_cast<uintptr_t>(g_primary.fb_pixels);
                vid.v_rowBytes = static_cast<unsigned long>(g_primary.fb.stride);
                vid.v_width = static_cast<unsigned long>(g_primary.fb.width);
                vid.v_height = static_cast<unsigned long>(g_primary.fb.height);
                vid.v_depth = 32ul;
                vid.v_display = 1ul;
                vid.v_length = g_primary.fb_frame_bytes;
                kpi_IOPlatformExpert_setConsoleInfo(platform, &vid, kPEGraphicsMode);
                klog("[malum:disp] Native KMS boot mode active (HDMI%u): %ux%u@%u.%03uHz pa=0x%llx "
                     "stride=%u\n",
                     g_primary.port, g_primary.fb.width, g_primary.fb.height,
                     g_primary.active_refresh_mhz / 1000u, g_primary.active_refresh_mhz % 1000u,
                     static_cast<unsigned long long>(g_primary.fb.phys_addr), g_primary.fb.stride);
            }
        }
    }
    if (g_secondary_prepared && hdmi_kms::is_supported() && g_secondary.has_edid &&
        g_secondary.edid_mode.timing_count > 0u) {
        const auto *usable = second_mode();
        const auto &pref = usable ? *usable : g_secondary.edid_mode.timings[0];
        const uint32_t hz_diff =
            (pref.refresh_mhz > 60000u) ? (pref.refresh_mhz - 60000u) : (60000u - pref.refresh_mhz);
        const bool need_sec_kms =
            usable && (second_stopped || !g_boot_scanouts_valid || pref.width != g_secondary.fb.width ||
                       pref.height != g_secondary.fb.height || hz_diff >= 500u);
        if (need_sec_kms) {
            if (!g_secondary.fb_lock) g_secondary.fb_lock = kpi_IOLockAlloc();
            bool switched = kms_apply_mode(g_secondary, pref, ModeChange::Boot);
            if (!switched && second_stopped) {
                /* The firmware's picture is gone: any picture is better than none. */
                mbox::EdidTiming plain{};
                mbox::compute_cvt_rb_timing(1920u, 1080u, 60u, plain);
                switched = kms_apply_mode(g_secondary, plain, ModeChange::Boot);
            }
            if (switched) {
                if (g_boot_scanouts_valid && g_secondary.port < 2u) {
                    g_boot_scanouts[g_secondary.port].fb = g_secondary.fb;
                }
                klog("[malum:disp] Native KMS secondary boot mode active (HDMI%u): %ux%u@%u.%03uHz pa=0x%llx "
                     "stride=%u\n",
                     g_secondary.port, g_secondary.fb.width, g_secondary.fb.height,
                     g_secondary.active_refresh_mhz / 1000u, g_secondary.active_refresh_mhz % 1000u,
                     static_cast<unsigned long long>(g_secondary.fb.phys_addr), g_secondary.fb.stride);
            }
        }
    }

    // Both the registry property and GetDigitalOutState are visible at registration.
    uint32_t hotplug_mode = 1u;
    (void)kpi_PE_parse_boot_argn("malum_hotplug", &hotplug_mode, sizeof(hotplug_mode));
    g_primary.digital_out_state = hotplug::connected_at_boot(g_primary.fb_is_firmware, hotplug_mode);
    register_mobile_framebuffer(prov);

    /* Prepare the HVS desktop and cursor planes. */
    hvs_cursor_init(g_primary);

    register_dual_boot_display(dual_en == 1u);

    /* Also attach Apple's built-in IOBootFramebuffer */
    IOService *fb = kpi_IOBootFramebuffer_alloc(&kpi_gMetaClass_IOBootFramebuffer);
    if (fb && kpi_IOService_init(fb, nullptr) && kpi_IOService_attach(fb, prov)) {
        int32_t score = 0;
        if (kpi_IOBootFramebuffer_probe(fb, prov, &score) && vcall<bool>(fb, kpi::kSlotStart, prov)) {
            kpi_IOService_registerService(fb, 0u);
            g_boot_fb = fb;
            klog("[malum:display] ONLINE! IOBootFramebuffer attached to %lux%lu HDMI/fallback FB @ 0x%llx!\n",
                 vid.v_width, vid.v_height, static_cast<unsigned long long>(g_primary.fb.phys_addr));
        } else {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(fb));
        }
    }
    /* Share the boot EDID before the hot-plug thread starts owning the DDC bus. */
    if (g_primary.fb_is_firmware && g_primary.has_edid && edid_src[0] == 'd' && g_hvs.valid() &&
        malum::hdmi_audio::enabled()) {
        malum::hdmi_audio::capture_boot_sink(ddc_port, g_primary.edid_raw, g_primary.edid_len,
                                             g_hvs.rd32(0) & 0xff, g_primary.edid_mode.monitor_name);
    } else if (malum::hdmi_audio::enabled()) {
        klog("[MALUM-AUDIO] no boot sink: firmware_fb=%d edid=%d edid_src=%c hvs=%d\n",
             g_primary.fb_is_firmware ? 1 : 0, g_primary.has_edid ? 1 : 0, edid_src[0] ? edid_src[0] : '-',
             g_hvs.valid() ? 1 : 0);
    }
    /* From here on the display follows the monitor (HDMI hot-plug). */
    if (g_primary.mfb_instance) {
        start_hotplug_monitor(hotplug_mode, g_primary.has_edid && edid_src[0] == 'd', ddc_port,
                              firmware_port_known);
    }
    return g_primary.mfb_instance != nullptr || g_boot_fb != nullptr;
}

uint32_t fb_snapshot(FramebufferDesc &out, uint32_t display) noexcept {
    auto &d = display ? g_secondary : g_primary;
    if (d.fb_lock) kpi_IOLockLock(d.fb_lock);
    out = d.fb;
    const uint32_t gen = d.fb_phys_gen;
    if (d.fb_lock) kpi_IOLockUnlock(d.fb_lock);
    return gen;
}

/* =========================================================================
 * Tear-free scanout: two to four framebuffers, flipped on the HVS6 display list.
 *
 * Buffer 0 is the firmware framebuffer (d.fb), buffers 1..3 physically contiguous allocations of the same
 * size and pitch (d.scan1, d.scan_more). malum_scanout_buffers=2|3|4 sets how many (default 3; fewer when
 * memory runs out). The V3D client renders a whole frame into a buffer that HVS6 does not read
 * (scanout_acquire), then scanout_flip() rewrites the primary plane's address in a fresh display list slot
 * and arms it in SCALER6_DISPX_LPTRS. HVS6 takes the armed list at the start of the next frame, so a frame
 * is never shown half old, half new. display_scanout_ring.hpp records which buffer each list scans, so the
 * list registers tell which buffers are busy (scanout_busy_locked).
 *
 * With two buffers, an acquire after a flip has to wait for the next frame start. A frame can then only
 * start at a frame start and must be flipped before the following one, or the display runs at half rate.
 * With three, the next frame is drawn while the flip waits for its frame start. A flip that arrives while
 * an earlier one is still armed replaces it (MalumPrimaryFlipsReplaced); the earlier frame is never shown.
 * Uses the same HVS6 display lists as cursor-only updates and is
 * not used with the firmware virtual-offset double buffer (d.fb_double_buffered).
 * ========================================================================= */
namespace {

// An acquire that finds every buffer busy polls this often: a buffer frees up at a frame start.
constexpr uint64_t kScanPollNs = 250000ULL;

uint64_t scan_phys(DisplayState &d, uint32_t idx) noexcept {
    if (!idx) return d.fb.phys_addr;
    const auto *r = scan_region(d, idx);
    return r && r->valid() ? static_cast<uint64_t>(r->phys) : 0u;
}

uint32_t hvs_frame_count(DisplayState &d) noexcept {
    if (d.offscreen) return 0u;
    return (g_hvs.rd32(hvs_status_reg(d.hvs_ch)) >> 16) & 0x3fu; /* SCALER6_DISPX_STATUS_FRCNT */
}

/* Frame info (display_frame_info.hpp): a thread that sleeps until the next frame start a client waits for,
 * reads the frame counter and tells the client. Nothing here runs until a client asks (SetNotify type 3).
 * Lock order: fb_lock, then g_info_lock; the thread sends with neither held. */
bool frame_info_sample_locked(DisplayState &d) noexcept {
    if (!__atomic_load_n(&g_info_on, __ATOMIC_ACQUIRE) || !d.hvs_cursor_ready) return false;
    auto &clock = d.info.clock;
    if (d.info.refresh_mhz != d.active_refresh_mhz) {
        uint64_t period = 0ULL;
        if (d.active_refresh_mhz)
            kpi_nanoseconds_to_absolutetime(1000000000000ULL / d.active_refresh_mhz, &period);
        d.info.refresh_mhz = d.active_refresh_mhz;
        clock.restart(period);
    }
    uint64_t before = 0ULL, after = 0ULL;
    kpi_clock_get_uptime(&before);
    const uint32_t count = hvs_frame_count(d);
    kpi_clock_get_uptime(&after);
    clock.sample(before, after, count);
    return clock.seen != 0ULL;
}

void frame_info_wake() noexcept {
    kpi_IOLockLock(g_info_lock);
    g_info_kick = true;
    kpi_IOLockWakeup(g_info_lock, &g_info_kick, true);
    kpi_IOLockUnlock(g_info_lock);
}

/* A swap was accepted or is about to be presented. Null: every swap so far is in the armed list, or changes
 * nothing. */
void frame_info_swap(DisplayState &d, const frameinfo::Swap *swap) noexcept {
    if (!__atomic_load_n(&g_info_on, __ATOMIC_ACQUIRE) || !d.fb_lock) return;
    kpi_IOLockLock(d.fb_lock);
    if (frame_info_sample_locked(d)) {
        const uint64_t next = d.info.clock.frame + 1u;
        if (swap) {
            d.info.queue.add(*swap, next);
            d.info.queue.swaps[d.info.queue.used - 1u].noted = d.info.clock.seen;
        } else {
            d.info.queue.all_flipped(next);
        }
        frame_info_wake();
    }
    kpi_IOLockUnlock(d.fb_lock);
}

/* QuartzCore's IOMFBServer::frame_info_callback takes the time in the kernel's continuous time base, which
 * is the uptime on a machine that never sleeps. */
void frame_info_send(const DisplayState &d, const frameinfo::Swap &swap, uint64_t time,
                     uint64_t unsure) noexcept {
    IOReturn rc = kIOReturnNotReady;
    uint32_t tags = 0u;
    kpi_IOLockLock(g_notify_lock);
    g_notify.for_frame_info(d.secondary, swap.client, [&](hotplug::NotifyClient<void> &to) {
        uint64_t a[frameinfo::kMaxArgs];
        tags = to.info.tags;
        const uint32_t n = frameinfo::message(a, tags, swap.id, time, to.info.last, swap.requested);
        if (time > to.info.last) to.info.last = time;
        rc = kpi_IOUserClient_sendAsyncResult64WithOptions(to.info.ref, kIOReturnSuccess, a, n,
                                                           1u /* kIOUserNotifyOptionCanDrop */);
        const bool ok = rc == kIOReturnSuccess;
        __atomic_fetch_add(ok ? &g_notices.sent : &g_notices.dropped, 1ULL, __ATOMIC_RELAXED);
        if (ok && unsure > d.info.clock.period / 16u)
            __atomic_fetch_add(&g_notices.rough, 1ULL, __ATOMIC_RELAXED);
    });
    kpi_IOLockUnlock(g_notify_lock);
    if (rc == kIOReturnNotReady) return;
    static uint64_t tried = 0ULL;
    if (++tried <= 3u || tried % 3600u == 0u)
        klog("[malum:frameinfo] #%llu: display %u, swap %u, tags 0x%x, frame start known to %llu ticks "
             "(rc=0x%x)\n",
             static_cast<unsigned long long>(tried), d.secondary ? 1u : 0u, swap.id, tags,
             static_cast<unsigned long long>(unsure), static_cast<uint32_t>(rc));
}

/* Tells about every swap that is on the glass. When to look again (0: when something is flipped). */
uint64_t frame_info_service(DisplayState &d) noexcept {
    for (;;) {
        if (!d.fb_lock) return 0ULL;
        frameinfo::Swap swap{};
        uint64_t time = 0ULL, at = 0ULL, now = 0ULL;
        kpi_IOLockLock(d.fb_lock);
        const auto &clock = d.info.clock;
        // Without a sample (hot-plug, no refresh rate) the waiting swaps still run out of patience.
        if (d.info.queue.used) (void)frame_info_sample_locked(d);
        kpi_clock_get_uptime(&now);
        const bool shown = d.info.queue.take(clock, now, swap, time);
        if (!shown) at = d.info.queue.next_look(clock, now);
        const uint64_t unsure = clock.hi - clock.lo;
        kpi_IOLockUnlock(d.fb_lock);
        if (!shown) return at;
        frame_info_send(d, swap, time, unsure);
    }
}

void frame_info_thread(void *) noexcept {
    for (;;) {
        uint64_t at = frame_info_service(g_primary);
        const uint64_t other = frame_info_service(g_secondary);
        if (!at || (other && other < at)) at = other;
        kpi_IOLockLock(g_info_lock);
        if (!g_info_kick) {
            if (at)
                (void)kpi_IOLockSleepDeadline(g_info_lock, &g_info_kick, at, kThreadUnint);
            else
                (void)kpi_IOLockSleep(g_info_lock, &g_info_kick, kThreadUnint);
        }
        g_info_kick = false;
        kpi_IOLockUnlock(g_info_lock);
    }
}

/* The first client that asks starts the thread. Callers hold their client's lock, not each other's. */
void frame_info_start() noexcept {
    static bool started = false;
    if (__atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL)) return;
    g_info_lock = kpi_IOLockAlloc();
    const bool ok = g_info_lock && kpi_IOCreateThread(frame_info_thread, nullptr);
    __atomic_store_n(&g_info_on, ok, __ATOMIC_RELEASE);
    klog("[malum:frameinfo] thread %s\n", ok ? "started" : "not started");
}

unsigned configured_scanout_buffers() noexcept {
    // cmdline.txt can be edited on any computer, so it overrides the packed boot-args.
    unsigned n = ring::buffers_arg(kpi_PE_boot_args());
    if (const unsigned c = ring::buffers_arg(bootdev::firmware_cmdline())) n = c;
    return n ? n : 3u;
}

/* Which buffers may HVS6 read now or from the next frame start on? Also records whether the newest flip
 * was taken over: confirmed when the list it executes (DISPX_DL.LACT) scans the armed buffer, even if a moved
 * pointer has armed a newer list since; unconfirmed once two frame-counter steps have passed since it was armed
 * (at least one frame start, where LPTRS is latched, lies in between). */
uint32_t scanout_busy_locked(DisplayState &d) noexcept {
    if (d.offscreen) { // only the newest picture has to stay, for an add-on
        d.scan_pending = false;
        return ring::bit(d.flips.armed);
    }
    frame_info_sample_locked(d);
    const uint32_t status = g_hvs.rd32(hvs_status_reg(d.hvs_ch));
    const uint32_t lact = g_hvs.rd32(hvs_dl_reg(d.hvs_ch)) & 0xfffu;
    const uint32_t head = g_hvs.rd32(hvs_lptrs_reg(d.hvs_ch)) & 0xfffu;
    /* a disabled display channel (DPMS off, mode change) scans nothing out: the armed list is taken when it
     * starts again. (INIT/RUN/EOF are phases of a running channel and do not count.) */
    const bool stopped = ((status >> 13) & 3u) == 0u; /* SCALER6_DISPX_STATUS_MODE_DISABLED */
    const uint32_t frcnt = (status >> 16) & 0x3fu;
    if (d.scan_pending) {
        auto retire = [&d](bool confirmed) noexcept {
            d.scan_stats.settle(confirmed);
            d.scan_pending = false;
        };
        bool seen = false;
        if (stopped) {
            retire(false);
            seen = true;
        } else {
            const uint32_t base = kHvs6DlistOff + lact * 4u;
            const auto pointer = base + hvs::pointer_word(g_hvs.rd32(base)) * 4u;
            const uint32_t low = g_hvs.rd32(pointer + 4u);
            if (low == static_cast<uint32_t>(d.scan_address)) {
                const uint64_t high = g_hvs.rd32(pointer) & 0xffu;
                // Count only a verified 40-bit address with the same list still active.
                retire(((high << 32) | low) == d.scan_address &&
                       (g_hvs.rd32(hvs_dl_reg(d.hvs_ch)) & 0xfffu) == lact);
                seen = true;
            }
        }
        if (!seen && ((frcnt - d.scan_arm_frcnt) & 0x3fu) >= 2u) retire(false);
    }
    return d.flips.busy({list_number(d.secondary, lact), list_number(d.secondary, head), stopped,
                         ((frcnt - d.list_frcnt) & 0x3fu) >= 2u});
}

/* `shown`: the surface whose picture the buffer holds, if a client's swap asked for it. */
void scanout_arm_locked(DisplayState &d, uint32_t idx, Raster layout = {}, uint32_t shown = 0u) noexcept {
    d.scan_layout = layout;
    const uint64_t pa = scan_phys(d, idx);
    d.hvs_primary[5] =
        (d.hvs_primary[5] & ~0xffu) | static_cast<uint32_t>((pa >> 32) & 0xffu); /* PTR0 upper addr */
    d.hvs_primary[6] = static_cast<uint32_t>(pa & 0xffffffffu);                  /* PTR1 */
    asm volatile("dsb sy" ::: "memory");
    d.flips.flipped(idx);
    commit_planes_locked(d); /* new list: primary plane (this buffer) + cursor plane, armed in LPTRS */
    d.scan_address = pa;
    d.scan_stats.settle();
    d.scan_arm_frcnt = hvs_frame_count(d);
    d.scan_pending = true;
    if (shown && frame_info_sample_locked(d)) {
        d.info.queue.flipped_to(shown, d.info.clock.frame + 1u);
        frame_info_wake();
    }
}

/* Give up flipping for good. Every single-buffer writer (the TFU present, the software swap path,
 * the console) draws into buffer 0, so buffer 0 must be on screen again, with the newest frame. */
void scanout_single_locked(DisplayState &d) noexcept {
    d.scan_broken = true;
    const auto *front = scan_region(d, d.flips.armed);
    if (d.flips.armed != 0u && front && front->valid() && d.fb_pixels) {
        const size_t bytes = static_cast<size_t>(d.fb.stride) * d.fb.height;
        mem_copy(d.fb_pixels, reinterpret_cast<const void *>(front->uncached_va), bytes);
        cpu_cache_clean_inv(d.fb_pixels, bytes);
        scanout_arm_locked(d, 0u);
    }
    d.scan_stats.settle();
    d.scan_pending = false;
}

/* Buffers 2 and 3, as many as malum_scanout_buffers asks for. A buffer that cannot be allocated is not
 * tried again until the next mode or framebuffer change; the output keeps the buffers it has. */
void scanout_extra(DisplayState &d, uint32_t gen, size_t bytes) noexcept {
    kpi_IOLockLock(d.fb_lock);
    const unsigned want = d.scan_target;
    const bool done = d.flips.count >= want || gen != d.fb_phys_gen;
    kpi_IOLockUnlock(d.fb_lock);
    if (done) return;
    for (uint32_t i = 2u; i < want; ++i) {
        kpi_IOLockLock(d.fb_lock);
        auto *r = scan_region(d, i);
        const bool needed = !r->valid() && !(d.scan_alloc_failed & ring::bit(i)) && gen == d.fb_phys_gen;
        kpi_IOLockUnlock(d.fb_lock);
        if (!needed) continue;
        platform::UncachedDmaRegion fresh{};
        const bool ok = fresh.alloc_scanout(bytes, 65536u);
        kpi_IOLockLock(d.fb_lock);
        if (!ok) {
            d.scan_alloc_failed = static_cast<uint8_t>(d.scan_alloc_failed | ring::bit(i));
        } else if (gen == d.fb_phys_gen && !r->valid()) {
            *r = fresh; // zeroed; it is drawn completely before it is first shown
            fresh = platform::UncachedDmaRegion{};
        }
        kpi_IOLockUnlock(d.fb_lock);
        fresh.release();
        if (!ok) {
            klog("[malum:scanout] scanout buffer %u (%lu bytes) could not be allocated\n", i,
                 static_cast<unsigned long>(bytes));
            break;
        }
    }
    kpi_IOLockLock(d.fb_lock);
    unsigned n = 2u;
    while (n < want) {
        const auto *r = scan_region(d, n);
        if (!r->valid() || r->size_bytes < bytes) break;
        ++n;
    }
    const bool changed = gen == d.fb_phys_gen && n != d.flips.count;
    if (changed) d.flips.count = static_cast<uint8_t>(n);
    kpi_IOLockUnlock(d.fb_lock);
    if (changed)
        klog("[malum:scanout] %u scanout buffers (malum_scanout_buffers=%u): fb2 pa=0x%llx fb3 pa=0x%llx\n",
             n, want, static_cast<unsigned long long>(scan_phys(d, 2u)),
             static_cast<unsigned long long>(scan_phys(d, 3u)));
}

bool scanout_setup(DisplayState &d) noexcept {
    if (d.scan_broken) return false;
    if (!d.scan_target) {
        d.scan_target = static_cast<uint8_t>(configured_scanout_buffers());
        klog("[malum:scanout] %s: %u scanout buffers wanted\n", d.secondary ? "secondary" : "primary",
             d.scan_target);
    }
    if (d.offscreen) { // both buffers are from the boot, and there is no list to be ready
        scanout_extra(d, d.fb_phys_gen, static_cast<size_t>(d.fb.stride) * d.fb.height);
        return true;
    }
    // Readiness first, also for a scan1 preallocated at boot: a buffer alone does not make a
    // flippable output (no lock, no armed HVS list, or a framebuffer it cannot hold).
    if (!d.hvs_cursor_ready && d.fb.phys_addr != 0ULL) hvs_cursor_init(d);
    // The primary plane must scan the buffer in front, which is any of the buffers after a flip.
    bool plane = false;
    uint32_t front = 0u, address = 0u;
    if (d.fb_lock) {
        kpi_IOLockLock(d.fb_lock);
        front = d.flips.armed;
        address = d.hvs_primary[6];
        plane = scanout::plane_scans(address, scan_phys(d, front));
        kpi_IOLockUnlock(d.fb_lock);
    }
    if (!d.hvs_cursor_ready || !d.cursor_memory.valid() || d.fb_double_buffered || !d.fb_lock ||
        !d.fb_pixels || d.fb.phys_addr == 0ULL || !plane) {
        if (d.fb_lock) {
            kpi_IOLockLock(d.fb_lock);
            scanout_single_locked(d);
            kpi_IOLockUnlock(d.fb_lock);
        } else {
            d.scan_broken = true;
        }
        klog("[malum:scanout] flipped scanout unavailable (hvs=%u cursor=%u fwdbl=%u plane=%u front=%u "
             "w6=0x%08x)\n",
             d.hvs_cursor_ready ? 1u : 0u, d.cursor_memory.valid() ? 1u : 0u, d.fb_double_buffered ? 1u : 0u,
             plane ? 1u : 0u, front, address);
        return false;
    }
    kpi_IOLockLock(d.fb_lock);
    const FramebufferDesc fb = d.fb;
    const uint32_t gen = d.fb_phys_gen;
    const size_t bytes = static_cast<size_t>(fb.stride) * fb.height;
    if (d.scan1.valid()) {
        const bool fits = bytes != 0u && d.scan1.size_bytes >= bytes;
        kpi_IOLockUnlock(d.fb_lock);
        if (!fits) {
            d.scan_broken = true;
            klog("[malum:scanout] preallocated second buffer (%lu bytes) is smaller than the frame (%lu)\n",
                 static_cast<unsigned long>(d.scan1.size_bytes), static_cast<unsigned long>(bytes));
            return false;
        }
        scanout_extra(d, gen, bytes);
        return true;
    }
    kpi_IOLockUnlock(d.fb_lock);
    platform::UncachedDmaRegion r{};
    if (bytes == 0u || bytes > fb.size || !r.alloc_scanout(bytes, 65536u)) {
        d.scan_broken = true;
        klog("[malum:scanout] second scanout buffer (%lu bytes) could not be allocated: single buffer\n",
             static_cast<unsigned long>(bytes));
        return false;
    }
    /* Copy what is on screen, so the first flip never shows an empty frame. Hot-plug may have
     * moved d.fb while allocating; copy only under fb_lock with the same generation, so the
     * source mapping cannot be released mid-copy (it is retired one change later, and two
     * changes could otherwise both happen during an unlocked copy). One copy at setup. */
    kpi_IOLockLock(d.fb_lock);
    if (gen != d.fb_phys_gen || d.scan1.valid()) {
        kpi_IOLockUnlock(d.fb_lock);
        r.release();
        return false; /* the framebuffer changed: set up again on the next acquire */
    }
    // The V3D wrote buffer 0 behind the CPU cache: drop any stale lines of the mapping first.
    cpu_cache_clean_inv(d.fb_pixels, bytes);
    mem_copy(reinterpret_cast<void *>(r.uncached_va), d.fb_pixels, bytes);
    asm volatile("dsb sy" ::: "memory");
    d.scan1 = r;
    d.flips.restart();
    d.scan_stats.settle();
    d.scan_pending = false;
    kpi_IOLockUnlock(d.fb_lock);
    klog("[malum:scanout] flipped scanout ready: fb0 pa=0x%llx fb1 pa=0x%llx %ux%u stride=%u ch%u\n",
         static_cast<unsigned long long>(d.fb.phys_addr), static_cast<unsigned long long>(d.scan1.phys),
         d.fb.width, d.fb.height, d.fb.stride, d.hvs_ch);
    scanout_extra(d, gen, bytes);
    return true;
}

} // namespace

// `buffers`: how many buffers the client can map. `surface`: prefer the buffer that holds its last picture.
static ScanoutResult scanout_acquire_for_display(DisplayState &d, uintptr_t owner, uint64_t timeout_us,
                                                 ScanoutBuffer &out, uint32_t buffers = 2u,
                                                 uint32_t surface = 0u) noexcept {
    if (!scanout_setup(d)) return ScanoutResult::kUnavailable;
    kpi_IOLockLock(d.fb_lock);
    if (d.scan_broken || !d.scan1.valid()) {
        kpi_IOLockUnlock(d.fb_lock);
        return ScanoutResult::kUnavailable;
    }
    if (d.scan_owner != 0u && d.scan_owner != owner) {
        kpi_IOLockUnlock(d.fb_lock);
        return ScanoutResult::kBusy;
    }
    d.scan_owner = owner;
    const uint32_t generation = d.fb_phys_gen;
    const uint64_t start = now_usec();
    bool waited = false;
    unsigned index;
    while ((index = d.flips.acquire(scanout_busy_locked(d), buffers, surface)) == ring::kNone) {
        if (now_usec() - start >= timeout_us) {
            if (dual_displays_published()) {
                // Every buffer may still be in use. Leave the armed flip in
                // place so a later swap can acquire a buffer safely.
                kpi_IOLockUnlock(d.fb_lock);
                return ScanoutResult::kUnavailable;
            }
            /* HVS6 did not take over an armed list within the timeout (it normally takes one frame):
             * give up on flipping for good and scan out buffer 0 again */
            const uint32_t front = d.flips.armed;
            scanout_single_locked(d);
            kpi_IOLockUnlock(d.fb_lock);
            klog("[malum:scanout] flip to buffer %u not taken over in %llu us (frcnt %u -> %u): single "
                 "buffer\n",
                 front, static_cast<unsigned long long>(timeout_us), d.scan_arm_frcnt, hvs_frame_count(d));
            return ScanoutResult::kUnavailable;
        }
        waited = true;
        uint64_t now_abs = 0, poll_abs = 0;
        kpi_clock_get_uptime(&now_abs);
        kpi_nanoseconds_to_absolutetime(kScanPollNs, &poll_abs);
        uint64_t deadline = now_abs + poll_abs;
        const auto &clk = d.info.clock;
        if (clk.seen != 0ULL && clk.period != 0ULL && (clk.hi - clk.lo) <= clk.period / 8u) {
            const uint64_t vblank_at = clk.look(clk.frame + 1u, now_abs);
            const uint64_t elapsed_us = now_usec() - start;
            const uint64_t rem_us = elapsed_us < timeout_us ? (timeout_us - elapsed_us) : 0ULL;
            uint64_t rem_abs = 0;
            kpi_nanoseconds_to_absolutetime(rem_us * 1000ULL, &rem_abs);
            if (vblank_at > deadline && vblank_at < now_abs + rem_abs) {
                deadline = vblank_at;
            }
        }
        (void)kpi_IOLockSleepDeadline(d.fb_lock, &d.flips, deadline, kThreadUnint);
        if (d.fb_phys_gen != generation || d.scan_broken || d.scan_owner != owner || !d.scan1.valid()) {
            kpi_IOLockUnlock(d.fb_lock);
            return ScanoutResult::kUnavailable;
        }
    }
    if (waited) {
        ++d.scan_stats.waits;
        d.scan_stats.wait_us += now_usec() - start;
    }
    out.index = index;
    out.front = d.flips.armed;
    out.phys = scan_phys(d, out.index);
    out.size = static_cast<uint32_t>(static_cast<size_t>(d.fb.stride) * d.fb.height);
    kpi_IOLockUnlock(d.fb_lock);
    return ScanoutResult::kOk;
}

// `surface`: whose picture the buffer holds (0: not a known surface's), for a later acquire to prefer.
// `only_lent`: refuse every buffer but the one handed out last.
static ScanoutResult scanout_flip_for_display(DisplayState &d, uintptr_t owner, uint32_t index,
                                              uint32_t *out_frame, Raster layout = {}, uint32_t surface = 0u,
                                              uint32_t shown = 0u, bool only_lent = false) noexcept {
    if (index >= ring::kMaxBuffers || !d.fb_lock) return ScanoutResult::kUnavailable;
    kpi_IOLockLock(d.fb_lock);
    if (d.scan_broken || !d.scan1.valid()) {
        kpi_IOLockUnlock(d.fb_lock);
        return ScanoutResult::kUnavailable;
    }
    if (d.scan_owner != owner) {
        kpi_IOLockUnlock(d.fb_lock);
        return ScanoutResult::kBusy;
    }
    /* only a buffer that no list reads may be flipped to: one handed out by scanout_acquire */
    if (!scan_phys(d, index) || (only_lent && d.flips.lent != index) ||
        !d.flips.flippable(index, scanout_busy_locked(d))) {
        kpi_IOLockUnlock(d.fb_lock);
        return ScanoutResult::kBadState;
    }
    // Still armed and not seen taken over: this flip takes its place, so it is never shown.
    if (d.scan_pending) d.scan_stats.replace();
    const uint64_t now = now_usec();
    if (d.scan_stats.armed)
        d.scan_stats.gap(now - d.scan_arm_us < 500000ULL ? (hvs_frame_count(d) - d.scan_arm_frcnt) & 0x3fu
                                                         : UINT32_MAX);
    d.scan_arm_us = now;
    scanout_arm_locked(d, index, layout, shown);
    d.flips.surface[index] = surface;
    d.scan_stats.arm();
    if (out_frame) *out_frame = d.scan_arm_frcnt;
    const uint64_t flips = d.scan_stats.armed, waits = d.scan_stats.waits;
    const uint32_t count = d.flips.count;
    kpi_IOLockUnlock(d.fb_lock);
    if (flips <= 4u || (flips % 3600u) == 0u)
        klog("[malum:scanout] flip #%llu -> buffer %u of %u (frcnt %u, acquires that waited: %llu)\n",
             static_cast<unsigned long long>(flips), index, count, d.scan_arm_frcnt,
             static_cast<unsigned long long>(waits));
    return ScanoutResult::kOk;
}

static void scanout_release_for_display(DisplayState &d, uintptr_t owner) noexcept {
    /* (d.scan1 may be unset while a hot-plug size change waits for its reallocation: the owner
     * is still dropped) */
    if (!d.fb_lock || owner == 0u) return;
    kpi_IOLockLock(d.fb_lock);
    if (d.scan_owner == owner) {
        /* the flipping client is gone: put its last frame into buffer 0 and scan that out again,
         * so every other writer of the firmware framebuffer is visible */
        const auto *front = scan_region(d, d.flips.armed);
        if (d.scan_layout.width && !d.scan_broken) {
            // A compact source cannot be exposed as the firmware's native raster.
            mem_zero(d.fb_pixels, d.fb_frame_bytes);
            cpu_cache_clean_inv(d.fb_pixels, d.fb_frame_bytes);
            scanout_arm_locked(d, 0u);
        } else if (d.flips.armed != 0u && !d.scan_broken && front && front->valid()) {
            mem_copy(d.fb_pixels, reinterpret_cast<const void *>(front->uncached_va),
                     static_cast<size_t>(d.fb.stride) * d.fb.height);
            cpu_cache_clean_inv(d.fb_pixels, static_cast<size_t>(d.fb.stride) * d.fb.height);
            scanout_arm_locked(d, 0u);
        }
        d.flips.lent = ring::kNone;
        d.scan_owner = 0u;
    }
    kpi_IOLockUnlock(d.fb_lock);
}

ScanoutStats scanout_stats(uint32_t display) noexcept {
    auto &d = display ? g_secondary : g_primary;
    if (!d.fb_lock) return {};
    kpi_IOLockLock(d.fb_lock);
    auto stats = d.scan_stats;
    stats.buffers = d.scan1.valid() && !d.scan_broken ? d.flips.count : 1u;
    kpi_IOLockUnlock(d.fb_lock);
    stats.presentation = d.conversions.snapshot();
    // Updated under present_lock, which a transfer may hold for a long time: each total stands alone.
    stats.direct = {__atomic_load_n(&d.direct_stats.frames, __ATOMIC_RELAXED),
                    __atomic_load_n(&d.direct_stats.encode_us, __ATOMIC_RELAXED),
                    __atomic_load_n(&d.direct_stats.gpu_us, __ATOMIC_RELAXED)};
    return stats;
}

NoticeStats notice_stats() noexcept {
    NoticeStats s{};
    s.sent = __atomic_load_n(&g_notices.sent, __ATOMIC_RELAXED);
    s.dropped = __atomic_load_n(&g_notices.dropped, __ATOMIC_RELAXED) +
                __atomic_load_n(&g_primary.info.queue.forgotten, __ATOMIC_RELAXED) +
                __atomic_load_n(&g_secondary.info.queue.forgotten, __ATOMIC_RELAXED);
    s.rough = __atomic_load_n(&g_notices.rough, __ATOMIC_RELAXED);
    for (uint32_t i = 0u; i < 2u; ++i)
        s.clients[i] = __atomic_load_n(&g_notify.info_armed[i], __ATOMIC_RELAXED);
    return s;
}

SwapTimes swap_times() noexcept {
    return g_swap_times;
}

ScanoutResult scanout_acquire(uintptr_t owner, uint64_t timeout_us, ScanoutBuffer &out,
                              uint32_t buffers) noexcept {
    return scanout_acquire_for_display(g_primary, owner, timeout_us, out, buffers);
}

ScanoutResult scanout_flip(uintptr_t owner, uint32_t index, uint32_t *out_frame) noexcept {
    return scanout_flip_for_display(g_primary, owner, index, out_frame);
}

void scanout_release(uintptr_t owner) noexcept {
    scanout_release_for_display(g_primary, owner);
}

bool addon_view(addon_scanout &out) noexcept {
    auto &d = g_primary;
    if (!d.fb_lock || d.fb.hdr_white) return false;
    __atomic_store_n(&g_addon_seen_us, now_usec(), __ATOMIC_RELEASE);
    kpi_IOLockLock(d.fb_lock);
    // The firmware's virtual-offset double buffer is not described here.
    const bool known = d.fb.phys_addr != 0ULL && !d.fb_double_buffered;
    if (known) {
        const Raster shown =
            d.scan_layout.width ? d.scan_layout : Raster{d.fb.width, d.fb.height, d.fb.stride};
        out.phys = scan_phys(d, d.flips.armed);
        out.width = shown.width;
        out.height = shown.height;
        out.pitch = shown.pitch;
        out.flip = static_cast<uint32_t>(d.scan_stats.armed);
        // The size is the bitmap's: the HVS may show it scaled to pointer.rect.
        const auto &p = d.pointer;
        const bool cursor =
            d.cursor_memory.valid() && p.rect.width > 0 && p.rect.height > 0 && p.width > 0 && p.height > 0;
        out.cursor = cursor ? d.cursor_memory.phys + d.cursor_storage.current * cursor::bank_bytes : 0ULL;
        out.cursor_x = p.rect.x;
        out.cursor_y = p.rect.y;
        out.cursor_w = static_cast<uint32_t>(p.width);
        out.cursor_h = static_cast<uint32_t>(p.height);
        out.cursor_pitch = cursor::row_bytes(static_cast<unsigned>(p.width));
        out.generation = d.fb_phys_gen;
        out.swap = __atomic_load_n(&g_desktop_swap, __ATOMIC_ACQUIRE);
    }
    kpi_IOLockUnlock(d.fb_lock);
    return known;
}

ScanoutResult addon_target(uintptr_t owner, addon_scanout &out) noexcept {
    auto &d = g_primary;
    if (owner == 0u) return ScanoutResult::kBusy; // 0 is "nobody" in scan_owner
    if (__atomic_load_n(&d.digital_out_state, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&g_addon_holds, __ATOMIC_ACQUIRE) || d.fb.hdr_white)
        return ScanoutResult::kUnavailable; // no monitor here to show it
    // scanout_setup() gives up flipping for good on an output that is not ready, so ask only a ready one.
    if (dual_swaps_active() || !d.hvs_cursor_ready || d.fb_double_buffered || !scanout_setup(d))
        return ScanoutResult::kBusy;
    auto result = ScanoutResult::kBusy;
    kpi_IOLockLock(d.fb_lock);
    // Looked at again under the lock: enable_dual_presentation() publishes its owner, then takes the display.
    if (!dual_swaps_active() && d.hvs_cursor_ready && !d.scan_broken && d.scan1.valid() &&
        (d.scan_owner == 0u || d.scan_owner == owner)) {
        // Buffers 0 and 1 only: an add-on tracks what each of two buffers misses.
        const unsigned index = d.flips.acquire(scanout_busy_locked(d), 2u);
        result = ScanoutResult::kBadState;
        if (index != ring::kNone) {
            d.scan_owner = owner;
            out.flip = index;
            out.phys = scan_phys(d, index);
            out.width = d.fb.width;
            out.height = d.fb.height;
            out.pitch = d.fb.stride;
            out.generation = d.fb_phys_gen;
            result = ScanoutResult::kOk;
        }
    }
    kpi_IOLockUnlock(d.fb_lock);
    return result;
}

ScanoutResult addon_flip(uintptr_t owner, uint32_t index) noexcept {
    if (owner == 0u) return ScanoutResult::kBusy;
    return scanout_flip_for_display(g_primary, owner, index, nullptr, {}, 0u, 0u, true);
}

IOMemoryDescriptor *retain_scanout_memory(uint32_t display, uint32_t index, bool &dram, uint64_t base,
                                          size_t bytes) noexcept {
    auto &d = display ? g_secondary : g_primary;
    if (!d.fb_lock || index >= ring::kMaxBuffers) return nullptr;
    kpi_IOLockLock(d.fb_lock);
    const auto *r = scan_region(d, index);
    auto *md = r ? reinterpret_cast<IOMemoryDescriptor *>(r->desc) : d.fb_md;
    const uint64_t address = r ? static_cast<uint64_t>(r->phys) : d.fb.phys_addr;
    const size_t available = r ? r->size_bytes : d.fb.size;
    if (r && !r->valid()) md = nullptr;
    if ((base && base != address) || bytes > available) md = nullptr;
    if (md) kpi_OSObject_retain(reinterpret_cast<const OSObject *>(md));
    dram = index || d.fb_dram;
    kpi_IOLockUnlock(d.fb_lock);
    return md;
}

namespace {

bool prepare_dual_scanout(DisplayState &d) noexcept {
    if (!g_swaps_lock) g_swaps_lock = kpi_IOLockAlloc();
    if (!d.present_lock) d.present_lock = kpi_IOLockAlloc();
    if (!d.fb_lock) d.fb_lock = kpi_IOLockAlloc();
    if (!d.fb_md)
        d.fb_md = kpi_IOMemoryDescriptor_withPhysicalAddress(d.fb.phys_addr, d.fb.size, kIODirectionInOut);
    if (!d.fb_map && d.fb_md) d.fb_map = kpi_IOMemoryDescriptor_map(d.fb_md, 0u);
    if (!d.fb_pixels && d.fb_map) {
        d.fb_pixels = reinterpret_cast<uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(d.fb_map));
    }
    if (!d.fb_lock || !d.present_lock || !d.fb_pixels) return false;
    hvs_cursor_init(d);
    if (!d.hvs_cursor_ready || d.hvs_ch != d.port) return false;
    kpi_IOLockLock(d.fb_lock);
    // PTR2 can read as zero in the boot list. The matched firmware mode
    // supplies the pitch for driver-owned display lists and TFU writes.
    d.hvs_primary[7] = (d.hvs_primary[7] & ~kScanoutPitchMask) | d.fb.stride;
    kpi_IOLockUnlock(d.fb_lock);
    return scanout_setup(d);
}

/* a picture is prepared in the back buffer. A client that never sends its swap blocks others this long. */
constexpr uint64_t kDirectHoldUs = 100000ULL;
bool direct_held_locked(const DisplayState &d) noexcept {
    return d.direct_state != 0u && d.direct_gen == d.fb_phys_gen &&
           now_usec() - d.direct_time < kDirectHoldUs;
}

/* 1 the picture's GPU job is done, 0 not yet, -1 it failed */
int direct_job_locked(DisplayState &d) noexcept {
    if (d.direct_seq == 0ULL) return 1;
    v3d::QueueStatus st;
    if (!v3d::wait_seqno(d.direct_seq, 0, st)) return 0;
    return st.outcome == v3d::JobOutcome::Succeeded ? 1 : -1;
}

/* The swap has come and the job is over: flip to the picture, or drop it if the job failed. */
void direct_show_locked(DisplayState &d, bool good) noexcept {
    const uintptr_t owner = __atomic_load_n(&g_dual_owner, __ATOMIC_ACQUIRE);
    const bool current = d.direct_gen == d.fb_phys_gen;
    d.direct_state = 0u;
    __atomic_store_n(&d.direct_seq, 0ULL, __ATOMIC_SEQ_CST);
    if (!good) d.conversions.failed();
    if (good && current && owner &&
        scanout_flip_for_display(d, owner, d.direct_index, nullptr, {}, d.direct_sid, d.direct_sid) ==
            ScanoutResult::kOk) {
        d.direct_shown = d.direct_sid;
        if (d.direct_finished) {
            __atomic_fetch_add(&d.direct_stats.frames, 1ULL, __ATOMIC_RELAXED);
            __atomic_fetch_add(&d.direct_stats.gpu_us, now_usec() - d.direct_finished, __ATOMIC_RELAXED);
            d.direct_finished = 0ULL;
        }
        if (++d.direct_flips <= 3u || (d.direct_flips % 36000u) == 0u) {
            klog("[malum:direct] flip #%llu surface=%u buffer=%u, left out %llu\n",
                 static_cast<unsigned long long>(d.direct_flips), d.direct_sid, d.direct_index,
                 static_cast<unsigned long long>(d.direct_skips));
        }
    } else {
        d.direct_shown = 0u;
    }
}

/* A picture that only waits for its GPU job: let it be shown before anything else happens to the buffers.
 * Gives present_lock up while it waits. */
void direct_settle_locked(DisplayState &d) noexcept {
    if (d.direct_state != 3u) return;
    const uint64_t seq = d.direct_seq;
    kpi_IOLockUnlock(d.present_lock);
    v3d::QueueStatus st;
    const bool done = v3d::wait_seqno(seq, 1000000ULL, st);
    kpi_IOLockLock(d.present_lock);
    if (d.direct_state == 3u && d.direct_seq == seq)
        direct_show_locked(d, done && st.outcome == v3d::JobOutcome::Succeeded);
}

IOReturn present_display_swap(MfbUcState *st, uint32_t sid) noexcept {
    auto &d = *st->display;
    if (g_swaps_lock) {
        kpi_IOLockLock(g_swaps_lock);
        g_surface_displays.swapped(sid, d.secondary ? 1u : 0u);
        kpi_IOLockUnlock(g_swaps_lock);
    }
    const auto owner = __atomic_load_n(&g_dual_owner, __ATOMIC_ACQUIRE);
    if (!owner || !d.present_lock || !__atomic_load_n(&d.digital_out_state, __ATOMIC_ACQUIRE)) {
        return kIOReturnNotReady;
    }

    const uint64_t begin = now_usec();
    kpi_IOLockLock(d.present_lock);
    const uint64_t locked = now_usec();
    if (d.direct_state == 3u) {
        if (d.direct_sid == sid) { // swapped already, its GPU job still runs
            kpi_IOLockUnlock(d.present_lock);
            return kIOReturnSuccess;
        }
        direct_settle_locked(d); // an older picture first
    }
    ScanoutBuffer back{};
    IOReturn ret = kIOReturnNotReady;
    if (d.present_failed || __atomic_load_n(&g_dual_owner, __ATOMIC_ACQUIRE) != owner ||
        __atomic_load_n(&g_dual_task, __ATOMIC_ACQUIRE) != st->owner) {
        kpi_IOLockUnlock(d.present_lock);
        return ret;
    }

    // A copy may be needed even before the first direct flip. Preserve
    // prepared and already shown images. Other surfaces can be rejected
    // before waiting for a buffer if they lack a required conversion.
    // A real copy still resolves its input again under both GPU locks.
    if (!d.direct_state && d.direct_shown != sid && d.fb_lock) {
        const auto start = now_usec();
        kpi_IOLockLock(d.fb_lock);
        const bool active = d.scan_owner == owner && !d.scan_broken && d.scan1.valid();
        kpi_IOLockUnlock(d.fb_lock);
        CopyTiming waits{};
        if (active && v3d::missing_conversion(sid, st->owner, owner, d.fb.hdr_white != 0u, waits)) {
            d.conversions.reject_before_acquire(locked - begin, waits, now_usec() - start);
            kpi_IOLockUnlock(d.present_lock);
            return kIOReturnUnsupported;
        }
    }
    const uint64_t acquiring = now_usec();
    if (scanout_acquire_for_display(d, owner, 45000u, back, ring::kMaxBuffers) == ScanoutResult::kOk) {
        const uint64_t acquired = now_usec();
        // Its own picture is still there however late the swap is: whoever else writes the buffer clears the state.
        const bool prepared = d.direct_sid == sid && d.direct_state == 2u && d.direct_index == back.index &&
                              d.direct_gen == d.fb_phys_gen;
        if (prepared || direct_held_locked(d)) {
            if (prepared) {
                const int job = direct_job_locked(d);
                if (job == 0) {
                    d.direct_state = 3u; // the GPU queue's thread flips to it: direct_job_done()
                    ret = kIOReturnSuccess;
                } else {
                    direct_show_locked(d, job > 0);
                    if (d.direct_shown == sid) ret = kIOReturnSuccess;
                }
            } else {
                // A newer picture is being drawn into the back buffer. Do not write an older one over it.
                // If it is this very picture, remember the swap: direct_finish() presents it.
                const bool early = d.direct_state == 1u && d.direct_sid == sid &&
                                   d.direct_index == back.index && d.direct_gen == d.fb_phys_gen;
                if (early) d.direct_swapped = true;
                d.conversions.held_swap(early);
                ++d.direct_skips;
                ret = kIOReturnSuccess;
            }
            kpi_IOLockUnlock(d.present_lock);
            return ret;
        }
        if (d.direct_state != 0u) d.conversions.expire();
        d.direct_state = 0u;
        if (d.direct_shown != 0u && d.direct_shown == sid) {
            // Swapped again without a new picture: it is on the screen already.
            kpi_IOLockUnlock(d.present_lock);
            return kIOReturnSuccess;
        }
        CopyTiming waits{};
        const uint64_t copying = now_usec();
        // The presentation lock pins the timing and DMA pair. Only driver-owned
        // buffers may use space beyond the firmware-visible native frame.
        const auto &front = d.secondary ? g_kms_fb1 : g_kms_fb0;
        const auto &allocation = back.index ? *scan_region(d, back.index) : front;
        const auto capacity = allocation.valid() && allocation.phys == back.phys
                                  ? static_cast<uint32_t>(allocation.size_bytes)
                                  : back.size;
        const Raster output{d.fb.width, d.fb.height, d.fb.stride};
        Raster layout{};
        const auto blit =
            v3d::present_iosurface_on_scanout(sid, st->owner, owner, d.port, back.index, back.phys, capacity,
                                              output, d.fb.hdr_white != 0u, layout, waits);
        const bool rejected = blit != CopyResult::Done && blit != CopyResult::Fault;
        if (rejected)
            d.conversions.stats.rejection.record(blit, locked - begin, acquired - acquiring, waits,
                                                 now_usec() - copying);
        d.conversions.copy_attempt(rejected);
        if (blit == CopyResult::Done) {
            const ScanoutResult flip =
                scanout_flip_for_display(d, owner, back.index, nullptr, layout, 0u, sid);
            if (flip == ScanoutResult::kOk) {
                ret = kIOReturnSuccess;
                d.direct_shown = 0u;
                if (d.scan_stats.armed <= 3u) {
                    klog("[malum:dual-hdmi] HDMI%u display-id=%u surface=%u flipped buffer=%u pa=0x%llx\n",
                         d.port, d.mfb_display_id, sid, back.index,
                         static_cast<unsigned long long>(back.phys));
                }
            }
        } else {
            // A failed hardware copy must not flip or recycle its destination.
            d.present_failed = blit == CopyResult::Fault;
            if (d.present_failed) d.conversions.failed();
            if (d.present_failed || d.rejected_presents++ < 8u) {
                klog("[malum:dual-hdmi] HDMI%u display-id=%u surface %u blit result=%u\n", d.port,
                     d.mfb_display_id, sid, static_cast<uint32_t>(blit));
            }
            ret = d.present_failed ? kIOReturnIOError : kIOReturnUnsupported;
        }
    }
    kpi_IOLockUnlock(d.present_lock);
    return ret;
}

} // namespace

namespace {

bool secondary_cursor_slots_free() noexcept {
    constexpr uint32_t first = list_base(true);
    constexpr uint32_t end = filter_address(true) + hvs::filter_words;
    if (!g_hvs.valid() && !g_hvs.map(kHvs6PhysBase, kHvs6MmioSize)) return false;
    const uint32_t revision = g_hvs.rd32(0u) & 0xffu;
    if (revision != 0x53u && revision != 0x54u) return false;
    g_hvs_d0 = revision == 0x54u;
    // The primary cursor may already own the preceding three slots. Check the
    // head and the currently executing list of every channel for overlap.
    for (uint32_t channel = 0; channel < 3u; ++channel) {
        if (g_secondary.fb_dram && channel == g_secondary.port) continue;
        const auto snapshot = hvs_channel_snapshot(channel);
        if (!snapshot.enabled()) continue;
        const uint32_t starts[2] = {snapshot.head, snapshot.list};
        for (uint32_t start : starts) {
            uint32_t word = start;
            bool terminated = false;
            for (uint32_t i = 0; i < 16u && word <= kHvsListAddressMask; ++i) {
                if (word >= first && word < end) return false;
                const uint32_t ctl0 = g_hvs.rd32(kHvs6DlistOff + word * 4u);
                if ((ctl0 & (1u << 31)) != 0u || (ctl0 & (1u << 30)) == 0u) {
                    terminated = true;
                    break;
                }
                const uint32_t length = (ctl0 >> 24) & 0x3fu;
                if (length == 0u || (word < end && word + length > first)) return false;
                word += length;
            }
            if (!terminated) return false;
        }
    }
    return true;
}

bool publish_secondary_display_node() noexcept {
    // IOMobileFramebuffer.framework counts /arm-io children by their OSData
    // device_type before waiting for the matching framebuffer services.
    if (!kpi_gIODTPlane) return false;
    IORegistryEntry *parent = kpi_IOBSDRegistryEntryForDeviceTree("/arm-io");
    if (!parent) return false;
    const char type[] = "ext-display-subsystem";
    OSData *data = kpi_OSData_withBytes(type, sizeof(type));
    IORegistryEntry *entry = data ? kpi_IORegistryEntry_alloc(&kpi_gMetaClass_IORegistryEntry) : nullptr;
    bool published = false;
    if (entry && kpi_IORegistryEntry_init(entry, nullptr) &&
        kpi_IORegistryEntry_setPropObj(entry, "device_type", reinterpret_cast<OSObject *>(data))) {
        kpi_IORegistryEntry_setName(entry, "disp-hdmi-secondary", kpi_gIODTPlane);
        published = kpi_IORegistryEntry_attachToParent(entry, parent, kpi_gIODTPlane);
    }
    if (entry) kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    if (data) kpi_OSObject_release(reinterpret_cast<const OSObject *>(data));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(parent));
    if (published) klog("[malum:dual-hdmi] second display counted at /arm-io/disp-hdmi-secondary\n");
    return published;
}

void register_dual_boot_display(bool enabled) noexcept {
    // The GPU starts after the display. enable_dual_presentation() checks that it is on.
    if (!enabled || !g_dual_lock || !g_secondary_prepared || !g_primary.mfb_instance) return;

    BootHdmiScanout primary;
    const bool scanouts_ok =
        (boot_hdmi_scanout(g_primary.port, primary) && primary.fb.phys_addr == g_primary.fb.phys_addr) ||
        (g_primary.fb_dram && g_secondary.fb_dram);
    // Check the secondary's lists and filter are free before anything programs them.
    if (!scanouts_ok || !secondary_cursor_slots_free()) {
        klog("[malum:dual-hdmi] boot scanouts or secondary HVS list space unavailable\n");
        return;
    }
    const bool pri_ready =
        g_primary.has_edid
            ? prepare_dual_scanout(g_primary)
            : (g_primary.fb_lock != nullptr &&
               (g_primary.present_lock || (g_primary.present_lock = kpi_IOLockAlloc()) != nullptr));
    const bool sec_ready = g_secondary.has_edid
                               ? prepare_dual_scanout(g_secondary)
                               : (g_secondary.fb_lock != nullptr && g_secondary.present_lock != nullptr &&
                                  g_secondary.fb_pixels != nullptr);
    if (!pri_ready || !sec_ready ||
        !create_mobile_framebuffer(g_secondary, static_cast<IOService *>(g_prov_instance))) {
        klog("[malum:dual-hdmi] independent boot scanout preparation failed\n");
        return;
    }
    if (!publish_secondary_display_node()) {
        kpi_IOService_terminate(static_cast<IOService *>(g_secondary.mfb_instance), 0u);
        g_secondary.mfb_instance = nullptr;
        klog("[malum:dual-hdmi] could not publish the second display count\n");
        return;
    }
    const bool kms_ok = hdmi_kms::is_supported();
    g_primary.fixed_timing = !kms_ok;
    g_secondary.fixed_timing = !kms_ok;
    build_display_mode_table(g_primary);
    publish_mode_properties(g_primary, static_cast<IOService *>(g_primary.mfb_instance));
    __atomic_store_n(&g_dual_published, true, __ATOMIC_RELEASE);
    kpi_IOService_registerService(static_cast<IOService *>(g_secondary.mfb_instance), 0u);
    if (g_secondary.has_edid) audio_sink_ready(g_secondary.port, g_secondary.edid_raw, g_secondary.edid_len);
}

} // namespace

IOReturn enable_dual_presentation(task_t task, uintptr_t owner) noexcept {
    if (!task || !owner || !dual_displays_published() || !v3d::is_online()) return kIOReturnUnsupported;
    kpi_IOLockLock(g_dual_lock);
    const uintptr_t current = __atomic_load_n(&g_dual_owner, __ATOMIC_ACQUIRE);
    if (current != 0u && current != owner) {
        kpi_IOLockUnlock(g_dual_lock);
        return kIOReturnBusy;
    }
    __atomic_store_n(&g_dual_task, task, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dual_owner, owner, __ATOMIC_RELEASE);
    // An add-on may still hold the first display, and every swap there would fail until it lets go.
    if (g_primary.fb_lock) {
        kpi_IOLockLock(g_primary.fb_lock);
        const uintptr_t holder = g_primary.scan_owner;
        kpi_IOLockUnlock(g_primary.fb_lock);
        if (holder != owner) scanout_release_for_display(g_primary, holder);
    }
    klog("[malum:dual-hdmi] native swap routing active: HDMI%u display-id=%u, HDMI%u display-id=%u\n",
         g_primary.port, g_primary.mfb_display_id, g_secondary.port, g_secondary.mfb_display_id);
    kpi_IOLockUnlock(g_dual_lock);
    return kIOReturnSuccess;
}

namespace {

bool connected(const DisplayState &d) noexcept {
    return __atomic_load_n(&d.digital_out_state, __ATOMIC_ACQUIRE) != 0u;
}

/* The surface has a new picture outside this display's buffers: its next swap has to copy that. */
void direct_forget(DisplayState &d, uint32_t sid) noexcept {
    if (!d.present_lock) return;
    kpi_IOLockLock(d.present_lock);
    if (d.direct_sid == sid) {
        direct_settle_locked(d);
        if (d.direct_sid == sid && d.direct_state != 0u) { // an older picture that was never swapped
            d.conversions.expire();
            d.direct_state = 0u;
        }
    }
    if (d.direct_shown == sid) d.direct_shown = 0u;
    kpi_IOLockUnlock(d.present_lock);
}

} // namespace

uint32_t direct_display(task_t task, uintptr_t owner, uint32_t sid) noexcept {
    constexpr uint32_t none = 2u;
    if (!sid || !owns_dual_presentation(task, owner)) return none;
    const bool first = connected(g_primary), second = connected(g_secondary);
    if (!first || !second) return first ? 0u : second ? 1u : none;
    if (!g_two_direct || !g_swaps_lock) return none;
    kpi_IOLockLock(g_swaps_lock);
    const uint32_t usual = g_surface_displays.find(sid);
    kpi_IOLockUnlock(g_swaps_lock);
    return usual < none ? usual : none;
}

/* WindowServer's driver converts a finished frame straight into the back buffer of its display and the
 * swap only flips to it, instead of converting into a buffer of its own that the swap then copies (8 MB, 5.7 ms).
 * kUnavailable / kBusy: the driver uses the copying way for this frame. `buffers`: how many scanout buffers
 * the driver can map (2 for drivers that know only MALUM_FB_PRIMARY and MALUM_FB_BACK). */
ScanoutResult direct_acquire(task_t task, uintptr_t owner, uint32_t display, uint32_t sid, uint32_t width,
                             uint32_t height, uint32_t pitch, ScanoutBuffer &out, bool &lost,
                             uint32_t buffers) noexcept {
    lost = false;
    if (display > 1u || !sid || !owns_dual_presentation(task, owner)) return ScanoutResult::kUnavailable;
    auto &d = display ? g_secondary : g_primary;
    auto &other = display ? g_primary : g_secondary;
    if (!d.present_lock || !connected(d)) return ScanoutResult::kUnavailable;
    // The surface may have been on the other display until now.
    if (__atomic_load_n(&other.direct_sid, __ATOMIC_RELAXED) == sid ||
        __atomic_load_n(&other.direct_shown, __ATOMIC_RELAXED) == sid)
        direct_forget(other, sid);
    kpi_IOLockLock(d.present_lock);
    direct_settle_locked(d);
    ScanoutResult r = ScanoutResult::kUnavailable;
    const bool held = direct_held_locked(d);
    if (d.direct_closed || (held && d.direct_sid != sid)) {
        r = ScanoutResult::kBusy; /* a mode change, or a finished picture still waits for its swap */
    } else if (!d.present_failed && d.fb.width == width && d.fb.height == height && d.fb.stride == pitch) {
        const uint32_t gen = d.fb_phys_gen;
        if (!held && d.direct_state != 0u) d.conversions.expire();
        if (held && d.direct_state == 2u) d.conversions.supersede();
        d.direct_state = 0u;
        // Prefer the buffer with this surface's previous picture: the driver then converts only what changed.
        r = scanout_acquire_for_display(d, owner, 45000u, out, buffers, sid);
        if (r == ScanoutResult::kOk) {
            d.direct_state = 1u;
            d.direct_swapped = false;
            d.direct_sid = sid;
            d.direct_index = out.index;
            d.direct_gen = gen;
            d.direct_seq = 0ULL;
            d.direct_time = now_usec();
            d.direct_acquired = d.direct_time;
            d.direct_finished = 0ULL;
            lost = d.conversions.acquire();
            out.hdr_white = d.fb.hdr_white;
        }
    }
    kpi_IOLockUnlock(d.present_lock);
    return r;
}

void direct_forget(uint32_t sid) noexcept {
    direct_forget(g_primary, sid);
    direct_forget(g_secondary, sid);
}

bool direct_finish(task_t task, uintptr_t owner, uint32_t display, uint32_t sid, uint32_t index, bool drawn,
                   uint64_t seqno) noexcept {
    if (display > 1u) return false;
    auto &d = display ? g_secondary : g_primary;
    if (!owns_dual_presentation(task, owner) || !d.present_lock) return false;
    kpi_IOLockLock(d.present_lock);
    const bool ok = d.direct_state == 1u && d.direct_sid == sid && d.direct_index == index;
    if (!ok || !drawn) d.conversions.failed();
    if (ok) {
        d.direct_state = drawn ? 2u : 0u;
        __atomic_store_n(&d.direct_seq, drawn ? seqno : 0ULL, __ATOMIC_SEQ_CST);
        d.direct_time = now_usec();
        if (drawn) {
            __atomic_fetch_add(&d.direct_stats.encode_us, d.direct_time - d.direct_acquired,
                               __ATOMIC_RELAXED);
            d.direct_finished = d.direct_time;
        }
        if (drawn && d.direct_swapped) {
            // Its swap was accepted while it was drawn: present it now, or when its GPU job is
            // done (direct_job_done handles state 3), as present_display_swap would have.
            const int job = direct_job_locked(d);
            if (job == 0)
                d.direct_state = 3u;
            else
                direct_show_locked(d, job > 0);
        }
        d.direct_swapped = false;
    }
    kpi_IOLockUnlock(d.present_lock);
    return ok;
}

/* Called by the GPU queue's thread after each job, with no lock held. */
void direct_job_done(uint64_t seqno, bool ok) noexcept {
    DisplayState *const displays[2] = {&g_primary, &g_secondary};
    for (auto *d : displays) {
        if (!d->present_lock || __atomic_load_n(&d->direct_seq, __ATOMIC_SEQ_CST) != seqno) continue;
        kpi_IOLockLock(d->present_lock);
        if (d->direct_state == 3u && d->direct_seq == seqno) direct_show_locked(*d, ok);
        kpi_IOLockUnlock(d->present_lock);
    }
}

bool owns_dual_presentation(task_t task, uintptr_t owner) noexcept {
    return owner && task && __atomic_load_n(&g_dual_owner, __ATOMIC_ACQUIRE) == owner &&
           __atomic_load_n(&g_dual_task, __ATOMIC_ACQUIRE) == task;
}

void release_dual_presentation(uintptr_t owner) noexcept {
    if (!owner || !g_dual_lock || __atomic_load_n(&g_dual_owner, __ATOMIC_ACQUIRE) != owner) return;
    kpi_IOLockLock(g_dual_lock);
    if (__atomic_load_n(&g_dual_owner, __ATOMIC_ACQUIRE) == owner) {
        __atomic_store_n(&g_dual_owner, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_dual_task, static_cast<task_t>(nullptr), __ATOMIC_RELEASE);
        if (g_swaps_lock) {
            kpi_IOLockLock(g_swaps_lock);
            g_surface_displays = {};
            kpi_IOLockUnlock(g_swaps_lock);
        }
        DisplayState *displays[2] = {&g_primary, &g_secondary};
        for (auto *d : displays) {
            if (!d->present_lock) continue;
            kpi_IOLockLock(d->present_lock);
            d->conversions.invalid = true;
            d->direct_state = 0u;
            d->direct_shown = 0u;
            if (d->fb_lock) {
                kpi_IOLockLock(d->fb_lock);
                if (d->scan_owner == owner) d->scan_owner = 0u;
                kpi_IOLockUnlock(d->fb_lock);
            }
            kpi_IOLockUnlock(d->present_lock);
        }
    }
    kpi_IOLockUnlock(g_dual_lock);
}

/* =========================================================================
 * HDMI hot-plug.
 *
 * register_display() runs once. If the monitor does not answer then (off, asleep, still starting,
 * or an LT6911UXC receiver restarting on a warm reboot), the firmware brings up no HDMI output and
 * the kext falls back to a RAM framebuffer that nothing scans out: 1920x1080 (offscreen_desktop), or the
 * packer's 1024x768 with malum_dual_hdmi=0 or without our mode setting. So a thread watches
 * the DDC bus (display_hotplug.hpp). When a monitor answers it reads the EDID, asks the firmware for a framebuffer in the monitor's preferred
 * mode, moves the IOMFB, the hardware cursor and the two-buffer scanout onto it, republishes the
 * EDID and the mode list, and sends the IOMobileFramebuffer hot-plug callout (state 1). When the
 * monitor goes away it sends state 0. Without a monitor, GetDigitalOutState is 0 (as on a Mac
 * mini without display), except while an add-on reads the desktop (hold_for_addon, follow_addon).
 * ========================================================================= */
namespace {

hotplug::Monitor g_mon{};
uint32_t g_hp_port = 0u; /* DDC port the monitor answered on last */
bool g_hp_boot_port_known = false;
uint32_t g_hp_quiet_logs = 0u; /* rate limit for repeated "still no framebuffer" lines */
uint32_t g_hp_mode_list_gen = 0u;
bool g_edid_from_ddc = false; /* the boot EDID came from the kext's own DDC read */

void hp_log_id(const char *what, uint32_t port, const hotplug::EdidId &id) noexcept {
    const uint16_t mfg = static_cast<uint16_t>((static_cast<uint16_t>(id.b[0]) << 8) | id.b[1]);
    const char m[4] = {static_cast<char>(((mfg >> 10) & 0x1Fu) + '@'),
                       static_cast<char>(((mfg >> 5) & 0x1Fu) + '@'), static_cast<char>((mfg & 0x1Fu) + '@'),
                       0};
    klog("[malum:hotplug] %s on DDC%u: %s product 0x%02x%02x serial %02x%02x%02x%02x\n", what, port,
         id.valid ? m : "---", id.b[3], id.b[2], id.b[7], id.b[6], id.b[5], id.b[4]);
}

/* Before the first DDC answer, a firmware-driven monitor can acquire EDID
 * only from its known connector. Otherwise probe the last port first. */
bool hp_probe(hotplug::EdidId &id, uint32_t &port, uint32_t st_out[2]) noexcept {
    const bool first_edid_on_known_port =
        g_hp_boot_port_known && !g_mon.ddc_seen && g_mon.state == hotplug::State::kConnected;
    const uint32_t port_count = first_edid_on_known_port ? 1u : 2u;
    for (uint32_t k = 0; k < port_count; ++k) {
        const uint32_t p = (g_hp_port + k) & 1u;
        uint8_t head[32];
        uint32_t st = 0u;
        const mbox::DdcProbe r = mbox::probe_ddc(p, head, &st);
        st_out[p] = st;
        if (r == mbox::DdcProbe::kEdid) {
            id = hotplug::edid_id_from(head, p);
            port = p;
            return true;
        }
    }
    id = hotplug::EdidId{};
    return false;
}

void hp_set_connection(uint64_t state) noexcept {
    if (state == 0u) malum::hdmi_audio::invalidate_link(g_primary.port);
    __atomic_store_n(&g_primary.digital_out_state, state, __ATOMIC_RELEASE);
    if (g_primary.mfb_instance) {
        kpi_IORegistryEntry_setPropBool(static_cast<IOService *>(g_primary.mfb_instance),
                                        "MalumDisplayConnected", state != 0u);
    }
    send_hotplug(g_primary, state);
}

// The monitor has gone, but an add-on still shows the desktop: macOS must keep drawing it.
bool hold_for_addon() noexcept {
    if (!addon_watching()) return false;
    klog("[malum:hotplug] no monitor, but an add-on shows the desktop: staying connected\n");
    malum::hdmi_audio::invalidate_link(g_primary.port);
    __atomic_store_n(&g_addon_holds, true, __ATOMIC_RELEASE);
    return true;
}

// Connects a display without a monitor when an add-on starts showing it, until it stops.
void follow_addon(hotplug::State state) noexcept {
    if (state == hotplug::State::kConnected) __atomic_store_n(&g_addon_holds, false, __ATOMIC_RELEASE);
    if (state != hotplug::State::kAbsent) return;
    const bool watched = addon_watching();
    const bool connected = __atomic_load_n(&g_primary.digital_out_state, __ATOMIC_ACQUIRE) != 0u;
    if (watched == g_addon_holds || (watched && connected)) return;
    klog("[malum:hotplug] add-on %s the desktop\n", watched ? "shows" : "no longer shows");
    __atomic_store_n(&g_addon_holds, watched, __ATOMIC_RELEASE);
    hp_set_connection(watched ? 1u : 0u);
}

/* Moves the IOMFB onto a new firmware framebuffer. The previous mapping stays valid until the
 * change after this one (a two-buffer setup may still be copying from it). */
bool hp_switch_fb(const mbox::FramebufferInfo &fbi) noexcept {
    IOMemoryDescriptor *md =
        kpi_IOMemoryDescriptor_withPhysicalAddress(fbi.phys_addr, fbi.size, kIODirectionInOut);
    IOMemoryMap *map = md ? kpi_IOMemoryDescriptor_map(md, 0u) : nullptr;
    uint8_t *pixels = map ? reinterpret_cast<uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(map)) : nullptr;
    if (!md || !map || !pixels || !g_primary.fb_lock) {
        klog("[malum:hotplug] cannot map framebuffer pa=0x%llx size=%u: keeping the old one\n",
             static_cast<unsigned long long>(fbi.phys_addr), fbi.size);
        if (map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
        if (md) kpi_OSObject_release(reinterpret_cast<const OSObject *>(md));
        return false;
    }
    const uint32_t frame = fbi.pitch * fbi.height;
    kpi_IOLockLock(g_primary.fb_lock);
    IOMemoryDescriptor *free_md = g_primary.fb_md_retired;
    IOMemoryMap *free_map = g_primary.fb_map_retired;
    g_primary.fb_md_retired = g_primary.fb_md;
    g_primary.fb_map_retired = g_primary.fb_map;
    g_primary.fb = {fbi.phys_addr, fbi.width, fbi.height, fbi.pitch, fbi.size};
    g_primary.fb_md = md;
    g_primary.fb_map = map;
    g_primary.fb_pixels = pixels;
    g_primary.fb_frame_bytes = frame;
    g_primary.fb_double_buffered = (fbi.virtual_height >= fbi.height * 2u) && (fbi.size >= frame * 2u);
    g_primary.fb_back_idx = g_primary.fb_double_buffered ? 1u : 0u;
    g_primary.fb_is_firmware = true;
    g_primary.offscreen = false;
    __atomic_store_n(&g_primary.fb_dram, false, __ATOMIC_RELEASE);
    g_primary.active_refresh_mhz = 60000u;
    /* the cursor display list and the two-buffer scanout refer to the old buffer and channel:
     * hold them until the HVS6 channel of the new buffer is found */
    g_primary.hvs_cursor_ready = false;
    g_primary.scan_stats.settle();
    g_primary.scan_pending = false;
    g_primary.scan_broken = true;
    /* buffers too small for the new mode: scanout_setup(g_primary) allocates new ones on the next acquire */
    const bool had_scan1 = g_primary.scan1.valid();
    RetiredScans free_scan = retire_small_scans_locked(g_primary, frame);
    const bool scan_realloc = had_scan1 && !g_primary.scan1.valid();
    kpi_IOLockUnlock(g_primary.fb_lock);
    free_scan.release();
    if (free_map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(free_map));
    if (free_md) kpi_OSObject_release(reinterpret_cast<const OSObject *>(free_md));

    if (g_prov_instance) {
        auto *prov = static_cast<IOService *>(g_prov_instance);
        kpi_IORegistryEntry_setPropU64(prov, "width", fbi.width, 32u);
        kpi_IORegistryEntry_setPropU64(prov, "height", fbi.height, 32u);
        kpi_IORegistryEntry_setPropU64(prov, "stride", fbi.pitch, 32u);
    }
    hvs_cursor_init(g_primary);
    /* publish: the generation the V3D client sees (GET_FB_INFO) changes only now, so a client
     * that re-maps on it finds the cursor and the two-buffer scanout of the new buffer ready */
    kpi_IOLockLock(g_primary.fb_lock);
    g_primary.scan_broken =
        false; /* new channel: two-buffer scanout is set up again (needs the cursor list) */
    ++g_primary.fb_phys_gen;
    ++g_primary.fb_generation;
    const uint32_t gen = g_primary.fb_phys_gen;
    kpi_IOLockUnlock(g_primary.fb_lock);
    klog("[malum:hotplug] framebuffer now pa=0x%llx %ux%u stride=%u size=%u (vh=%u dbl=%u) gen=%u, HVS scans "
         "it: %s%s\n",
         static_cast<unsigned long long>(fbi.phys_addr), fbi.width, fbi.height, fbi.pitch, fbi.size,
         fbi.virtual_height, g_primary.fb_double_buffered ? 1u : 0u, gen,
         g_primary.hvs_cursor_ready ? "yes" : "no (see [malum:hvs] lines)",
         scan_realloc ? ", second scanout buffer reallocated on next acquire" : "");
    return true;
}

/* Is a firmware HDMI output still running? (Some HVS6 display channel enabled in ctrl0 bit 31
 * and not reporting MODE=disabled. With no monitor the firmware leaves either ctrl0=0 or an
 * enabled channel whose status is disabled and frozen.) Only the verified C0/D0 layouts are
 * read; otherwise the answer is "running" and nothing changes. */
bool hvs_output_running() noexcept {
    if (!g_hvs.valid() && !g_hvs.map(kHvs6PhysBase, kHvs6MmioSize)) return true;
    const uint32_t vid = g_hvs.rd32(0x00u) & 0xFFu;
    if (vid != 0x53u && vid != 0x54u) return true;
    g_hvs_d0 = (vid == 0x54u);
    for (uint32_t ch = 0; ch < 3u; ++ch) {
        if ((g_hvs.rd32(hvs_ctrl0_reg(ch)) & (1u << 31)) != 0u &&
            !hvs_status_disabled(g_hvs.rd32(hvs_status_reg(ch))))
            return true;
    }
    return false;
}

/* Firmware framebuffer for the monitor: preferred mode, then 1920x1080, then 1024x768. */
bool hp_bring_up(const mbox::EdidMode &mode, mbox::FramebufferInfo &fbi) noexcept {
    uint32_t boot_w = 0u, boot_h = 0u;
    (void)parse_boot_res_arg(boot_w, boot_h);
    hotplug::Mode cand[4];
    const uint32_t n = hotplug::scanout_candidates(boot_w, boot_h, mode.width, mode.height, cand);
    for (uint32_t i = 0; i < n; ++i) {
        const bool ok = alloc_vc_fb_safe(cand[i].w, cand[i].h, fbi);
        const mbox::FbAllocDiag &d = mbox::last_fb_alloc_diag();
        klog("[malum:hotplug] firmware framebuffer %ux%u: %s (call=%u msg=0x%08x phys rc=0x%08x %ux%u, alloc "
             "rc=0x%08x "
             "base=0x%08x size=%u pitch=%u)\n",
             cand[i].w, cand[i].h, ok ? "allocated" : "refused", d.call_ok, d.msg_code, d.phys_rc, d.phys_w,
             d.phys_h, d.alloc_rc, d.alloc_base, d.alloc_size, d.pitch);
        if (ok) return true;
    }
    return false;
}

enum class ConnectKind : uint8_t { kFresh, kSwap, kFirstEdid };

/* Reads the EDID and (re)configures scanout for it. Returns false if the monitor cannot be
 * driven yet (no EDID, or the firmware gave no framebuffer): macOS stays at "no display". */
bool hp_connect(ConnectKind kind, uint32_t port, hotplug::EdidId &out_id) noexcept {
    uint8_t raw[mbox::kEdidMaxBytes];
    uint32_t len = 0u;
    static mbox::EdidMode mode; /* hot-plug thread only; parse_edid_full clears it */
    if (!mbox::read_ddc_edid_on_port(port, raw, &len) || !mbox::parse_edid_full(raw, len, mode)) {
        klog("[malum:hotplug] DDC%u full EDID read failed: monitor not driven yet\n", port);
        out_id = hotplug::EdidId{};
        return false;
    }
    out_id = hotplug::edid_id_from(raw, port);
    g_hp_port = port;
    g_edid_from_ddc = true;
    klog("[malum:hotplug] EDID (ddc%u, %uB): mfg=%s pid=0x%04x name='%s' native=%ux%u@%u.%03uHz (%ux%u cm) "
         "timings=%u\n",
         port, len, mode.manufacturer, mode.product_id, mode.monitor_name[0] ? mode.monitor_name : "HDMI",
         mode.width, mode.height, mode.refresh_mhz / 1000u, mode.refresh_mhz % 1000u, mode.width_cm,
         mode.height_cm, mode.timing_count);

    uint32_t boot_w = 0u, boot_h = 0u;
    (void)parse_boot_res_arg(boot_w, boot_h);
    hotplug::Mode cand[4];
    const uint32_t n = hotplug::scanout_candidates(boot_w, boot_h, mode.width, mode.height, cand);
    const uint32_t old_port = g_primary.port;
    const bool port_switched = (kind != ConnectKind::kFirstEdid && port != old_port);
    /* the firmware chose the mode of a display it brought up itself: keep it */
    bool realloc = port_switched || (kind != ConnectKind::kFirstEdid && n > 0u &&
                                     hotplug::needs_new_scanout(g_primary.fb_is_firmware, g_primary.fb.width,
                                                                g_primary.fb.height, cand[0]));
    if (!realloc && kind != ConnectKind::kFirstEdid && g_primary.fb_is_firmware && !hvs_output_running()) {
        /* same size, but the firmware stopped its HDMI output while the monitor was away */
        klog(
            "[malum:hotplug] framebuffer %ux%u is the right size but no HVS6 channel runs: new framebuffer\n",
            g_primary.fb.width, g_primary.fb.height);
        realloc = true;
    }
    if ((kind == ConnectKind::kSwap || g_addon_holds) &&
        __atomic_load_n(&g_primary.digital_out_state, __ATOMIC_ACQUIRE) != 0u) {
        /* another monitor replaced this one between two polls, or the display an add-on held: macOS first
         * sees the old one go, as with a real unplug, and stops presenting before the framebuffer may
         * change */
        klog("[malum:hotplug] monitor replaced: reporting the old one removed first\n");
        __atomic_store_n(&g_addon_holds, false, __ATOMIC_RELEASE);
        hp_set_connection(0u);
        kpi_IOSleep(1000u);
    }
    if (realloc) {
        malum::hdmi_audio::invalidate_link(old_port);
        bool kms_ok = false;
        if (hdmi_kms::is_supported() && mode.timing_count > 0u) {
            if (port_switched && !dual_displays_published()) {
                /* Disable the previous HVS6 channel + PV + PHY before re-using dlist slot 0x600
                 * on the new port; otherwise both channels collide on the same display list & UPM! */
                hdmi_kms::disable_port(old_port);
            }
            g_primary.port = port;
            g_primary.edid_mode.is_hdmi = mode.is_hdmi;
            g_primary.edid_mode.scdc_supported = mode.scdc_supported;
            mbox::EdidTiming target;
            mem_zero(&target, sizeof(target));
            if (boot_w >= 640u && boot_h >= 480u) {
                bool have_target = false;
                for (uint32_t i = 0u; i < mode.timing_count; ++i) {
                    if (mode.timings[i].width == boot_w && mode.timings[i].height == boot_h &&
                        (mode.timings[i].flags & mbox::kEdidFlagHasDtd)) {
                        target = mode.timings[i];
                        have_target = true;
                        break;
                    }
                }
                if (!have_target) {
                    mbox::compute_cvt_rb_timing(boot_w, boot_h, 60u, target);
                    have_target = (target.pclk_hz >= 25000000u && target.pclk_hz <= 600000000u);
                }
                if (have_target && (target.pclk_hz <= 340000000u || mode.scdc_supported)) {
                    kms_ok = kms_apply_mode(g_primary, target);
                }
            } else {
                /* Try preferred EDID timing first, then lower valid EDID timings, then 1920x1080 CVT-RB. */
                for (uint32_t i = 0u; i < mode.timing_count && !kms_ok; ++i) {
                    const auto &t = mode.timings[i];
                    if ((t.flags & mbox::kEdidFlagHasDtd) && t.pclk_hz >= 25000000u &&
                        t.pclk_hz <= 600000000u && (t.pclk_hz <= 340000000u || mode.scdc_supported)) {
                        kms_ok = kms_apply_mode(g_primary, t);
                    }
                }
            }
            if (!kms_ok && g_primary.fb_dram) {
                mbox::compute_cvt_rb_timing(1920u, 1080u, 60u, target);
                kms_ok = kms_apply_mode(g_primary, target);
            }
            if (kms_ok && !g_primary.cursor_memory.valid()) hvs_cursor_init(g_primary);
        }
        if (!kms_ok && !g_primary.fb_dram) {
            uint8_t fw_edid[128];
            const bool fw_edid_ok = mbox::get_edid_block(0u, fw_edid);
            klog("[malum:hotplug] bringing up scanout: current fb %ux%u (%s), firmware displays=%u, firmware "
                 "EDID read %s\n",
                 g_primary.fb.width, g_primary.fb.height,
                 g_primary.fb_is_firmware ? "firmware" : "RAM fallback, not scanned out",
                 mbox::get_num_displays(), fw_edid_ok ? "ok" : "failed");
            bool cursor_was_ready = false;
            if (g_primary.fb_lock) {
                /* Return HVS6 to buffer 0 (d.fb.phys_addr) before asking VideoCore for a framebuffer
                 * so a no-op mailbox realloc does not leave HVS6 scanning scan1 (breaking hvs_cursor_init). */
                bool armed_buf0 = false;
                kpi_IOLockLock(g_primary.fb_lock);
                cursor_was_ready = g_primary.hvs_cursor_ready;
                // Awake, as the firmware's blanking below: hvs_cursor_init looks for the desktop's plane.
                const bool asleep = g_primary.blanked;
                g_primary.blanked = false;
                if (cursor_was_ready && (asleep || g_primary.flips.armed != 0u)) {
                    scanout_arm_locked(g_primary, 0u);
                    armed_buf0 = true;
                }
                g_primary.hvs_cursor_ready = false;
                kpi_IOLockUnlock(g_primary.fb_lock);
                if (armed_buf0) kpi_IOSleep(25u);
            }
            mbox::blank_screen(false);
            mbox::FramebufferInfo fbi{};
            if (!hp_bring_up(mode, fbi) || !hp_switch_fb(fbi)) {
                if (g_primary.fb_lock && cursor_was_ready) {
                    /* the firmware refused: it still scans the old buffer through our display list */
                    kpi_IOLockLock(g_primary.fb_lock);
                    g_primary.hvs_cursor_ready = true;
                    kpi_IOLockUnlock(g_primary.fb_lock);
                }
                return false;
            }
        }
    } else if (kind != ConnectKind::kFirstEdid && g_primary.fb_dram && g_primary.kms_active &&
               hdmi_kms::is_supported()) {
        /* Same monitor / active HDMI->DP bridge replugged on a KMS-owned output:
         * re-train PHY/PLL, AVI InfoFrame, and HDMI 2.0 SCDC scrambling (>340 MHz) so
         * active DP adapters that lost power/SCDC state on unplug recover immediately. */
        g_primary.port = port;
        g_primary.edid_mode.is_hdmi = mode.is_hdmi;
        g_primary.edid_mode.scdc_supported = mode.scdc_supported;
        (void)kms_apply_mode(g_primary, g_primary.active_kms_timing);
    }

    if (g_primary.fb_lock) kpi_IOLockLock(g_primary.fb_lock);
    bool new_monitor = !g_primary.has_edid || len != g_primary.edid_len;
    for (uint32_t i = 0; !new_monitor && i < len; ++i)
        new_monitor = raw[i] != g_primary.edid_raw[i];
    mem_copy(g_primary.edid_raw, raw, len);
    g_primary.edid_len = len;
    mem_copy(&g_primary.edid_mode, &mode, sizeof(mode));
    g_primary.has_edid = true;
    /* same monitor on the same framebuffer: keep the mode table (and a scaled mode the user chose) */
    const bool rebuild = new_monitor || realloc;
    if (rebuild) {
        g_primary.timing_id_base = kTimingIdBase + 32u * ((++g_hp_mode_list_gen) & 7u);
        build_display_mode_table(g_primary);
    }
    if (g_primary.fb_lock) kpi_IOLockUnlock(g_primary.fb_lock);
    const bool was_connected = __atomic_load_n(&g_primary.digital_out_state, __ATOMIC_ACQUIRE) != 0u;
    if (rebuild) {
        g_display_count = mbox::get_num_displays();
        if (g_primary.mfb_instance)
            publish_mode_properties(g_primary, static_cast<IOService *>(g_primary.mfb_instance));
    }
    klog("[malum:hotplug] display %ux%u ready: %u modes (ids %u..), %s, %s\n", g_primary.fb.width,
         g_primary.fb.height, g_primary.mode_count, g_primary.timing_id_base,
         realloc ? "new firmware framebuffer" : "framebuffer kept",
         rebuild ? "EDID and modes republished" : "same monitor, modes kept");
    if (g_primary.fb_is_firmware) audio_sink_ready(port, raw, len);
    /* a callout only when macOS has something to re-read: the state or the modes changed */
    if (rebuild || !was_connected) hp_set_connection(1u);
    return true;
}

void poll_dual_connector(DisplayState &d, hotplug::Monitor &monitor, uint32_t interval) noexcept {
    uint8_t head[32];
    const bool present = mbox::probe_ddc(d.port, head) == mbox::DdcProbe::kEdid;
    const auto id = present ? hotplug::edid_id_from(head, d.port) : hotplug::EdidId{};
    const auto event = monitor.on_probe(present, id, interval);
    if (event == hotplug::Event::kNone) return;
    ModeGuard mode_guard(d);
    auto *service = static_cast<IOService *>(d.mfb_instance);
    if (event == hotplug::Event::kDisconnect && !d.secondary && hold_for_addon()) return;
    // A monitor that replaces the held display: macOS sees that one go first.
    const bool held = !d.secondary && g_addon_holds;
    if (event == hotplug::Event::kDisconnect || event == hotplug::Event::kChanged || held) {
        __atomic_store_n(&d.digital_out_state, 0u, __ATOMIC_RELEASE);
        kpi_IORegistryEntry_setPropBool(service, "MalumDisplayConnected", false);
        malum::hdmi_audio::invalidate_link(d.port);
        send_hotplug(d, 0u);
        if (event == hotplug::Event::kDisconnect) return;
        if (held) {
            __atomic_store_n(&g_addon_holds, false, __ATOMIC_RELEASE);
            kpi_IOSleep(1000u);
        }
    }

    uint8_t raw[mbox::kEdidMaxBytes];
    uint32_t len = 0u;
    mbox::EdidMode mode;
    if (!mbox::read_ddc_edid_on_port(d.port, raw, &len) || !mbox::parse_edid_full(raw, len, mode)) {
        monitor.scanout_failed(id);
        return;
    }

    if (d.fb_dram && hdmi_kms::is_supported()) {
        /* KMS-owned output (works identically on C0 and D0, including standby port first-connect):
         * always re-train PHY/PLL, AVI InfoFrame, and HDMI 2.0 SCDC (>340 MHz) on reconnect so
         * active HDMI->DP adapters and late-plugged 2nd monitors come up cleanly without reboot. */
        bool new_edid = !d.has_edid || len != d.edid_len;
        for (uint32_t i = 0u; !new_edid && i < len; ++i)
            new_edid = (raw[i] != d.edid_raw[i]);
        const uint32_t old_w = d.fb.width;
        const uint32_t old_h = d.fb.height;
        const bool was_kms = d.kms_active;
        mem_copy(d.edid_raw, raw, len);
        mem_copy(&d.edid_mode, &mode, sizeof(mode));
        d.edid_len = len;
        d.has_edid = true;

        bool keep_current = was_kms && !new_edid;
        if (was_kms && !keep_current) {
            for (uint32_t i = 0u; i < mode.timing_count; ++i) {
                if (mode.timings[i].width == d.active_kms_timing.width &&
                    mode.timings[i].height == d.active_kms_timing.height) {
                    keep_current = true;
                    break;
                }
            }
        }
        bool kms_ok = false;
        if (keep_current && (d.active_kms_timing.pclk_hz <= 340000000u || mode.scdc_supported)) {
            kms_ok = kms_apply_mode(d, d.active_kms_timing);
        }
        if (!kms_ok) {
            for (uint32_t i = 0u; i < mode.timing_count && !kms_ok; ++i) {
                const auto &t = mode.timings[i];
                if ((t.flags & mbox::kEdidFlagHasDtd) && t.pclk_hz >= 25000000u && t.pclk_hz <= 600000000u &&
                    (t.pclk_hz <= 340000000u || mode.scdc_supported)) {
                    kms_ok = kms_apply_mode(d, t);
                }
            }
        }
        if (!kms_ok) {
            mbox::EdidTiming fb_t{};
            mbox::compute_cvt_rb_timing(1920u, 1080u, 60u, fb_t);
            kms_ok = kms_apply_mode(d, fb_t);
        }
        if (!kms_ok) {
            monitor.scanout_failed(id);
            return;
        }
        if (!d.cursor_memory.valid() || !d.hvs_cursor_ready) {
            hvs_cursor_init(d);
        }
        if (!was_kms || new_edid || d.fb.width != old_w || d.fb.height != old_h) {
            d.timing_id_base =
                (d.secondary ? (kTimingIdBase + 256u) : kTimingIdBase) + 32u * ((++g_hp_mode_list_gen) & 7u);
            build_display_mode_table(d);
        }
    } else {
        // Legacy firmware-owned fallback when KMS is disabled (pi5_kms=0).
        const auto channel = c0_channel_snapshot(d.port);
        HvsPlane plane{};
        uint32_t ctl0 = 0u;
        kpi_IOLockLock(d.fb_lock);
        const bool has_buffer = channel.running() &&
                                read_c0_linear_plane(d.port, channel.list, plane, ctl0) &&
                                (plane.address == d.fb.phys_addr || driver_scan_buffer(d, plane.address)) &&
                                plane.width == d.fb.width && plane.height == d.fb.height;
        kpi_IOLockUnlock(d.fb_lock);
        if (!has_buffer) {
            monitor.scanout_failed(id);
            return;
        }
        mem_copy(d.edid_raw, raw, len);
        mem_copy(&d.edid_mode, &mode, sizeof(mode));
        d.edid_len = len;
        d.has_edid = true;
    }
    publish_mode_properties(d, service);
    __atomic_store_n(&d.digital_out_state, 1u, __ATOMIC_RELEASE);
    kpi_IORegistryEntry_setPropBool(service, "MalumDisplayConnected", true);
    audio_sink_ready(d.port, raw, len);
    monitor.connected(hotplug::edid_id_from(raw, d.port));
    send_hotplug(d, 1u);
}

struct DisplayWatchGuard {
    DisplayWatchGuard() noexcept {
        if (g_dual_lock) kpi_IOLockLock(g_dual_lock);
    }
    ~DisplayWatchGuard() {
        if (g_dual_lock) kpi_IOLockUnlock(g_dual_lock);
    }
};

void hp_thread(void *) noexcept {
    klog("[malum:hotplug] monitor watch started: %s, DDC seen=%u, polling every %u ms (%u ms with a "
         "display)\n",
         g_mon.state == hotplug::State::kConnected   ? "display connected"
         : g_mon.state == hotplug::State::kNoScanout ? "monitor present, no framebuffer yet"
                                                     : "no display",
         g_mon.ddc_seen ? 1u : 0u, hotplug::Monitor::kPollAbsentMs, hotplug::Monitor::kPollConnectedMs);
    bool last_answer = g_mon.ddc_seen;
    hotplug::Monitor per_port[2];
    bool dual_started = false;
    for (;;) {
        const uint32_t interval = dual_started ? hotplug::Monitor::kPollAbsentMs : g_mon.poll_interval_ms();
        kpi_IOSleep(interval);
        DisplayWatchGuard guard;
        if (g_notify_lock) {
            kpi_IOLockLock(g_notify_lock);
            resend_hotplug_locked();
            kpi_IOLockUnlock(g_notify_lock);
        }
        if (dual_displays_published()) {
            if (!dual_started) {
                const bool pri_conn = __atomic_load_n(&g_primary.digital_out_state, __ATOMIC_ACQUIRE) != 0u;
                const bool sec_conn = __atomic_load_n(&g_secondary.digital_out_state, __ATOMIC_ACQUIRE) != 0u;
                per_port[g_primary.port].boot(pri_conn, g_primary.has_edid,
                                              g_primary.has_edid
                                                  ? hotplug::edid_id_from(g_primary.edid_raw, g_primary.port)
                                                  : hotplug::EdidId{});
                per_port[g_secondary.port].boot(
                    sec_conn, g_secondary.has_edid,
                    g_secondary.has_edid ? hotplug::edid_id_from(g_secondary.edid_raw, g_secondary.port)
                                         : hotplug::EdidId{});
                dual_started = true;
            }
            poll_dual_connector(g_primary, per_port[g_primary.port], interval);
            poll_dual_connector(g_secondary, per_port[g_secondary.port], interval);
            follow_addon(per_port[g_primary.port].state);
            continue;
        }
        hotplug::EdidId seen{};
        uint32_t port = g_hp_port;
        uint32_t st[2] = {0u, 0u};
        const bool answered = hp_probe(seen, port, st);
        if (answered != last_answer) {
            if (answered)
                hp_log_id("monitor answers", port, seen);
            else
                klog("[malum:hotplug] DDC silent (DDC0 st=0x%x, DDC1 st=0x%x)\n", st[0], st[1]);
            last_answer = answered;
        }
        const hotplug::Event ev = g_mon.on_probe(answered, seen, interval);
        if (ev == hotplug::Event::kNone) {
            follow_addon(g_mon.state);
            continue;
        }
        if (ev != hotplug::Event::kRetry || g_hp_quiet_logs < 6u) {
            klog("[malum:hotplug] event %s\n", hotplug::event_name(ev));
        }
        hotplug::EdidId id{};
        ModeGuard mode_guard(g_primary);
        switch (ev) {
        case hotplug::Event::kConnect:
        case hotplug::Event::kRetry:
            g_hp_port = port;
            if (hp_connect(ConnectKind::kFresh, port, id)) {
                g_mon.connected(id);
                g_hp_quiet_logs = 0u;
            } else {
                g_mon.scanout_failed(id.valid ? id : seen);
                if (g_hp_quiet_logs < 6u && ++g_hp_quiet_logs == 6u) {
                    klog("[malum:hotplug] still no framebuffer: retrying every %u ms, further retries not "
                         "logged\n",
                         hotplug::Monitor::kRetryScanoutMs);
                }
            }
            break;
        case hotplug::Event::kChanged: {
            g_hp_port = port;
            const bool first_edid = !g_primary.has_edid || !g_edid_from_ddc;
            const ConnectKind kind = first_edid ? ConnectKind::kFirstEdid : ConnectKind::kSwap;
            if (hp_connect(kind, port, id)) {
                g_mon.connected(id);
            } else if (kind == ConnectKind::kSwap) {
                /* the new monitor could not be driven: it is not connected for macOS */
                if (__atomic_load_n(&g_primary.digital_out_state, __ATOMIC_ACQUIRE) != 0u)
                    hp_set_connection(0u);
                g_mon.scanout_failed(id.valid ? id : seen);
            } else {
                g_mon.connected(id.valid ? id : seen); /* firmware display keeps running */
            }
            break;
        }
        case hotplug::Event::kDisconnect:
            if (hold_for_addon()) break;
            klog("[malum:hotplug] monitor removed (DDC silent for %u polls): display disconnected\n",
                 hotplug::Monitor::kRemoveConfirm);
            hp_set_connection(0u);
            break;
        case hotplug::Event::kNone:
            break;
        }
    }
}

} // namespace

void start_hotplug_monitor(uint32_t mode_arg, bool edid_from_ddc, uint32_t ddc_port,
                           bool firmware_port_known) noexcept {
    if (mode_arg == 0u) {
        klog("[malum:hotplug] disabled by malum_hotplug=0: display decided at boot, always reported "
             "connected\n");
        return;
    }
    g_edid_from_ddc = edid_from_ddc;
    g_hp_port = ddc_port;
    g_hp_boot_port_known = firmware_port_known;
    const hotplug::EdidId boot_id = (g_primary.has_edid && edid_from_ddc)
                                        ? hotplug::edid_id_from(g_primary.edid_raw, ddc_port)
                                        : hotplug::EdidId{};
    g_mon.boot(g_primary.fb_is_firmware, g_primary.has_edid && edid_from_ddc, boot_id);
    klog("[malum:hotplug] boot: %s -> GetDigitalOutState=%u (malum_hotplug=%u)\n",
         g_primary.fb_is_firmware ? "firmware framebuffer scanned out"
                                  : "no firmware display (RAM fallback framebuffer)",
         static_cast<uint32_t>(g_primary.digital_out_state), mode_arg);
    if (!mbox::is_ready() || !kpi_IOCreateThread(hp_thread, nullptr)) {
        klog("[malum:hotplug] monitor watch thread not started (mailbox ready=%u)\n",
             mbox::is_ready() ? 1u : 0u);
    }
}

} // namespace malum::display
