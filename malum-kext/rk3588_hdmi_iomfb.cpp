/* Radxa ROCK 5B (RK3588) IOMobileFramebufferLegacy + UserClient (Milestone HDMI-M2).
 *
 * Bridges macOS 27.2.1 (26B131) WindowServer / QuartzCore onto RK3588 VOP2 HDMI0:
 *   - Publishes /arm-io/disp0 ("display-subsystem") in IODeviceTree before WindowServer boots.
 *   - Registers intermediate AppleCLCD2 + RavynRk3588MobileFramebuffer (IOMobileFramebufferLegacy)
 *     + IOMobileFramebufferRavynUserClient with IOAVFamily TimingElements/ColorElements.
 *   - Composites macOS 27.2.1 0x6e0-byte 2-layer (desktop + cursor) and legacy SwapSubmit
 *     IOSurfaces into double-buffered 32-bit Low-DRAM VOP2 scanout buffers and flips Esmart0.
 */

#include "display_hotplug.hpp"
#include "display_modes.hpp"
#include "display_scanout.hpp"
#include "display_software_frame.hpp"
#include "display_swap.hpp"
#include "rk3588_hdmi_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_hdmi {

void vop2_flip_fb(uint32_t fb_pa_32) noexcept;
void vop2_set_standby(bool standby) noexcept;

namespace {

namespace scanout = malum::display::scanout;
namespace cursor = malum::display::cursor;
namespace modes = malum::display::modes;
namespace hotplug = malum::display::hotplug;

inline constexpr uint32_t kMfbInstanceSize = 0x2000u;
inline constexpr uint32_t kUcInstanceSize = 0x280u;
inline constexpr uint32_t kUcStateOffset = 0x180u;
inline constexpr uint32_t kGammaTableSize = 0xC0Cu;
inline constexpr uint32_t kSwapBufOffset = 0x00800000u; /* 8 MiB stride between buffer 0 & buffer 1 */
inline constexpr char kFramebufferClientName[] = "IOMobileFramebufferRavynUserClient";

struct MfbUcState {
    task_t owner;
    IOLock *lock;
    bool closed;
    bool powered;
    malum::display::SwapReceipts swaps;
    uint32_t background;
    uint32_t last_surface_id[4];
    uint32_t block_log_count;
};
static_assert(kUcStateOffset + sizeof(MfbUcState) <= kUcInstanceSize, "MfbUcState outgrew kUcInstanceSize");

inline MfbUcState *uc_state(void *self) noexcept {
    return reinterpret_cast<MfbUcState *>(static_cast<uint8_t *>(self) + kUcStateOffset);
}

CustomMetaClass g_clcd2_meta{};
CustomMetaClass g_mfb_meta{};
CustomMetaClass g_mfb_uc_meta{};
uint64_t *g_mfb_vptr = nullptr;
uint64_t *g_mfb_uc_vptr = nullptr;
using DtorFn = void (*)(void *);
DtorFn g_mfb_uc_base_dtor = nullptr;
void *g_mfb_instance = nullptr;
IOSurfaceRoot *g_surface_root = nullptr;

IOLock *g_fb_lock = nullptr;
IOLock *g_notify_lock = nullptr;
hotplug::NotifyTable<void> g_notify{};

uint32_t g_width = 0u;
uint32_t g_height = 0u;
uint32_t g_stride = 0u;
uint32_t g_frame_bytes = 0u;
uint64_t g_fb_pa = 0ULL;
uint8_t *g_fb_va = nullptr;
bool g_double_buffered = false;
uint32_t g_back_idx = 1u;

uint8_t *g_desktop_shadow = nullptr;
bool g_desktop_valid = false;
uint32_t *g_cursor_pixels = nullptr;
cursor::Snapshot g_cursor{};
bool g_cursor_visible = false;

uint32_t g_display_id = 1u;
uint32_t g_color_remap_mode = 0u;
uint8_t *g_gamma_table = nullptr;
bool g_gamma_valid = false;
uint64_t g_swap_count = 0ULL;
bool g_sw_accel_fb_mapped = false;

const OSMetaClass *mfb_get_meta(const void *) noexcept { return g_mfb_meta.as_meta(); }
const OSMetaClass *mfb_uc_get_meta(const void *) noexcept { return g_mfb_uc_meta.as_meta(); }
OSObject *alloc_null(const OSMetaClass *) noexcept { return nullptr; }
void dtor_noop(void *) noexcept {}

uint32_t mfb_display_width(const void *) noexcept { return g_width; }
uint32_t mfb_display_height(const void *) noexcept { return g_height; }
void mfb_get_display_size(const void *, uint32_t *w, uint32_t *h) noexcept {
    if (w) *w = g_width;
    if (h) *h = g_height;
}
uint32_t mfb_get_framebuffer_id(const void *) noexcept { return g_display_id; }

uint32_t u32_to_f32_bits(uint32_t v) noexcept {
    if (v == 0u) return 0u;
    uint32_t msb = 31u;
    while (msb > 0u && ((v >> msb) & 1u) == 0u) --msb;
    const uint32_t exp = msb + 127u;
    const uint32_t mant = (msb > 23u) ? (v >> (msb - 23u)) : (v << (23u - msb));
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
    if (OSObject *b = kpi_OSBoolean_withBoolean(val)) {
        kpi_OSDictionary_setObject(d, key, b);
    }
}

void dict_set_subdict(OSObject *d, const char *key, OSObject *sub) noexcept {
    if (!d || !key || !sub) return;
    kpi_OSDictionary_setObject(d, key, sub);
    kpi_OSObject_release(sub);
}

OSObject *make_color_point(uint32_t x16, uint32_t y16, uint32_t gamma16) noexcept {
    OSObject *pt = kpi_OSDictionary_withCapacity(3u);
    if (!pt) return nullptr;
    dict_set_u32(pt, "X", x16);
    dict_set_u32(pt, "Y", y16);
    dict_set_u32(pt, "Gamma", gamma16);
    return pt;
}

IOSurfaceRoot *get_surface_root() noexcept {
    if (g_surface_root) return g_surface_root;
    OSDictionary *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
    if (!match) return nullptr;
    IOService *svc = kpi_IOService_copyMatchingService(match);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
    if (svc) g_surface_root = reinterpret_cast<IOSurfaceRoot *>(svc);
    return g_surface_root;
}

void notify_forget(void *uc) noexcept {
    if (!g_notify_lock) return;
    void *drop[hotplug::kNotifyTypes]{};
    uint32_t n = 0u;
    kpi_IOLockLock(g_notify_lock);
    g_notify.remove(uc, [&](void *p) {
        if (n < hotplug::kNotifyTypes) drop[n++] = p;
    });
    kpi_IOLockUnlock(g_notify_lock);
    for (uint32_t i = 0u; i < n; ++i) kpi_ipc_port_release_send(drop[i]);
}

IOReturn mfb_uc_registerNotificationPort(void *self, void *port, uint32_t type, uint32_t) noexcept {
    auto *st = uc_state(self);
    if (!st->lock) return kIOReturnNotOpen;
    if (!g_notify_lock) return kIOReturnNotReady;
    void *old = nullptr;
    kpi_IOLockLock(st->lock);
    kpi_IOLockLock(g_notify_lock);
    const IOReturn rc =
        g_notify.register_port_if_open(st->closed, self, type, port, [&](void *p) { old = p; });
    kpi_IOLockUnlock(g_notify_lock);
    kpi_IOLockUnlock(st->lock);
    if (old) kpi_ipc_port_release_send(old);
    return rc;
}

/* Present g_desktop_shadow + optional g_cursor onto the VOP2 back buffer and flip Esmart0.
 * Caller must hold g_fb_lock. */
void present_composited_locked() noexcept {
    if (!g_fb_va || !g_desktop_shadow || !g_desktop_valid) return;
    const uint32_t idx = g_double_buffered ? g_back_idx : 0u;
    const uint32_t buf_off = idx ? kSwapBufOffset : 0u;
    uint8_t *dst_va = g_fb_va + buf_off;
    const uint32_t dst_pa = static_cast<uint32_t>(g_fb_pa + buf_off);

    /* Fast 64-bit copy of the clean desktop plane into the VOP2 back buffer. */
    auto *out64 = reinterpret_cast<uint64_t *>(dst_va);
    const auto *in64 = reinterpret_cast<const uint64_t *>(g_desktop_shadow);
    const size_t qwords = g_frame_bytes / sizeof(uint64_t);
    for (size_t i = 0u; i < qwords; ++i) out64[i] = in64[i];

    if (g_cursor_visible && g_cursor.pixels && g_cursor.width > 0 && g_cursor.height > 0) {
        ClipRect csrc{}, cdst{};
        const ClipRect raw_src{0, 0, g_cursor.width, g_cursor.height};
        const ClipRect raw_dst{g_cursor.rect.x, g_cursor.rect.y, g_cursor.rect.width, g_cursor.rect.height};
        if (clip_overlay_rects(raw_src, raw_dst, g_width, g_height, csrc, cdst)) {
            const scanout::Canvas target{dst_va, g_width, g_height, g_stride};
            const scanout::Image cur_img{reinterpret_cast<const uint8_t *>(g_cursor.pixels),
                                         static_cast<uint32_t>(g_cursor.width),
                                         static_cast<uint32_t>(g_cursor.height),
                                         cursor::source_side * 4u,
                                         static_cast<uint64_t>(cursor::source_side) * cursor::source_side * 4u};
            (void)target.draw(cur_img, {csrc.x, csrc.y, csrc.w, csrc.h}, {cdst.x, cdst.y, cdst.w, cdst.h},
                              false, nullptr);
        }
    }

    cpu_cache_clean_inv(dst_va, g_frame_bytes);
    if (g_double_buffered) {
        vop2_flip_fb(dst_pa);
        g_back_idx = idx ^ 1u;
    }
    ++g_swap_count;
    if (g_swap_count == 1ULL || (g_swap_count % 600ULL) == 0ULL) {
        klog("[RK3588-HDMI] WindowServer swap #%llu presented (%ux%u cursor=%u pa=0x%08x)\n",
             static_cast<unsigned long long>(g_swap_count), g_width, g_height, g_cursor_visible ? 1u : 0u,
             dst_pa);
    }
}

bool paint_layer0_locked(IOSurfaceRoot *root, task_t owner, uint32_t sid, scanout::Rect src, scanout::Rect dst,
                         uint32_t bg) noexcept {
    if (!g_desktop_shadow) return false;
    auto *surface = kpi_IOSurfaceRoot_lookupSurface(root, sid, owner);
    if (!surface) return false;
    auto *memory = kpi_IOSurface_getMemoryDescriptor(surface);
    auto *mapping = memory ? kpi_IOMemoryDescriptor_map(memory, 0u) : nullptr;
    bool ok = false;
    if (mapping) {
        const auto *base = reinterpret_cast<const uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(mapping));
        const scanout::Image img{base, kpi_IOSurface_getWidth(surface), kpi_IOSurface_getHeight(surface),
                                 kpi_IOSurface_getBytesPerRow(surface), kpi_IOMemoryDescriptor_getLength(memory)};
        const scanout::Rect from =
            (src.width > 0 && src.height > 0)
                ? src
                : scanout::Rect{0, 0, static_cast<int32_t>(img.width), static_cast<int32_t>(img.height)};
        const scanout::Rect to =
            (dst.width > 0 && dst.height > 0)
                ? dst
                : scanout::Rect{0, 0, static_cast<int32_t>(g_width), static_cast<int32_t>(g_height)};
        const scanout::Canvas shadow{g_desktop_shadow, g_width, g_height, g_stride};
        ok = shadow.draw(img, from, to, true, &bg);
        if (ok) g_desktop_valid = true;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mapping));
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(surface));
    return ok;
}

void update_cursor_locked(IOSurfaceRoot *root, task_t owner, const cursor::Update &upd) noexcept {
    if (!g_cursor_pixels) return;
    if (!upd.surface) {
        g_cursor_visible = false;
        g_cursor.rect = {};
        return;
    }
    auto *surface = kpi_IOSurfaceRoot_lookupSurface(root, upd.surface, owner);
    auto *memory = surface ? kpi_IOSurface_getMemoryDescriptor(surface) : nullptr;
    auto *map = memory ? kpi_IOMemoryDescriptor_map(memory, 0u) : nullptr;
    scanout::Image img{};
    const uint32_t fmt = surface ? kpi_IOSurface_getPixelFormat(surface) : 0u;
    if (map) {
        img = {reinterpret_cast<const uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(map)),
               kpi_IOSurface_getWidth(surface), kpi_IOSurface_getHeight(surface),
               kpi_IOSurface_getBytesPerRow(surface), kpi_IOMemoryDescriptor_getLength(memory)};
    }
    if (upd.accepts(img, fmt)) {
        g_cursor.pixels = g_cursor_pixels;
        (void)g_cursor.refresh(upd, img);
        g_cursor_visible = true;
    } else {
        g_cursor_visible = false;
        g_cursor.rect = {};
    }
    if (map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
    if (surface) kpi_OSObject_release(reinterpret_cast<const OSObject *>(surface));
}

IOReturn handle_swap_submit(MfbUcState *st, const uint32_t *in, uint32_t in_size) noexcept {
    if (!in || in_size < 0x108u) return kIOReturnBadArgument;
    const uint32_t ticket = (in_size == 0x6E0u) ? in[0x98u / 4u] : st->swaps.issued;
    if (!st->swaps.claim(ticket)) return kIOReturnNotReady;

    auto *root = get_surface_root();
    if (!root || !g_fb_lock) return kIOReturnSuccess;

    if (in_size == 0x6E0u) {
        const uint32_t updates = in[0x14Cu / 4u];
        const uint32_t disabled = in[0x150u / 4u];
        const uint32_t sids[4] = {in[0x9Cu / 4u], in[0xA0u / 4u], in[0xA4u / 4u], in[0xA8u / 4u]};
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (updates & (1u << i)) st->last_surface_id[i] = (disabled & (1u << i)) ? 0u : sids[i];
        }
        /* When RavynRk3588Metal maps MALUM_FB_PRIMARY directly, it owns presentation to Buffer 0. */
        if (__atomic_load_n(&g_sw_accel_fb_mapped, __ATOMIC_ACQUIRE)) {
            return kIOReturnSuccess;
        }
        auto rect = [in](uint32_t off, uint32_t layer) {
            const uint32_t *v = in + off / 4u + layer * 4u;
            return scanout::Rect{static_cast<int32_t>(v[0]), static_cast<int32_t>(v[1]),
                                 static_cast<int32_t>(v[2]), static_cast<int32_t>(v[3])};
        };

        kpi_IOLockLock(g_fb_lock);
        bool dirty = false;
        if (st->powered) {
            if (updates & 1u) {
                if ((disabled & 1u) || sids[0] == 0u) {
                    if (g_desktop_shadow) {
                        const scanout::Canvas shadow{g_desktop_shadow, g_width, g_height, g_stride};
                        shadow.clear(st->background);
                        g_desktop_valid = true;
                        dirty = true;
                    }
                } else if (paint_layer0_locked(root, st->owner, sids[0], rect(0xACu, 0u), rect(0x10Cu, 0u),
                                               st->background)) {
                    dirty = true;
                }
            }
            if (updates & cursor::mask) {
                update_cursor_locked(root, st->owner, cursor::Update::read(in));
                dirty = true;
            }
            if (dirty) present_composited_locked();
        }
        kpi_IOLockUnlock(g_fb_lock);
        return kIOReturnSuccess;
    }

    scanout::SoftwareFrame frame(in, in_size, st->background);
    st->background = frame.background;
    if (!frame.count) return kIOReturnSuccess;

    kpi_IOLockLock(g_fb_lock);
    if (st->powered && g_desktop_shadow) {
        const scanout::Canvas shadow{g_desktop_shadow, g_width, g_height, g_stride};
        for (unsigned n = 0u; n < frame.count; ++n) {
            const auto &p = frame.planes[n];
            auto *surface = kpi_IOSurfaceRoot_lookupSurface(root, p.surface, st->owner);
            if (!surface) continue;
            auto *memory = kpi_IOSurface_getMemoryDescriptor(surface);
            auto *map = memory ? kpi_IOMemoryDescriptor_map(memory, 0u) : nullptr;
            if (map) {
                const scanout::Image img{reinterpret_cast<const uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(map)),
                                         kpi_IOSurface_getWidth(surface), kpi_IOSurface_getHeight(surface),
                                         kpi_IOSurface_getBytesPerRow(surface),
                                         kpi_IOMemoryDescriptor_getLength(memory)};
                if (frame.paint(shadow, p, img)) st->last_surface_id[p.slot] = p.surface;
                kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
            }
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(surface));
        }
        if (frame.painted) {
            g_desktop_valid = true;
            present_composited_locked();
        }
    }
    kpi_IOLockUnlock(g_fb_lock);
    return kIOReturnSuccess;
}

void mfb_uc_dtor_d1(void *self) noexcept {
    auto *st = uc_state(self);
    if (IOLock *lk = st->lock) {
        kpi_IOLockLock(lk);
        st->closed = true;
        if (!st->powered) {
            st->powered = true;
            vop2_set_standby(false);
        }
        kpi_IOLockUnlock(lk);
    }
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

bool mfb_uc_initWithTask4(void *self, task_t task, void *sec, uint32_t type, OSDictionary *props) noexcept {
    if (!kpi_IOUserClient_initWithTask4(self, task, sec, type, props)) return false;
    auto *st = uc_state(self);
    mem_zero(st, sizeof(*st));
    st->owner = task;
    st->lock = kpi_IOLockAlloc();
    st->powered = true;
    st->background = 0xFF000000u;
    return st->lock != nullptr;
}

IOReturn mfb_uc_clientClose(void *self) noexcept {
    auto *st = uc_state(self);
    if (st->lock) {
        kpi_IOLockLock(st->lock);
        st->closed = true;
        st->swaps.cancel_all();
        if (!st->powered) {
            st->powered = true;
            vop2_set_standby(false);
        }
        kpi_IOLockUnlock(st->lock);
    }
    notify_forget(self);
    kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

IOReturn out_u64(IOExternalMethodArguments *args, uint64_t val) noexcept {
    if (!args->scalarOutput || args->scalarOutputCount < 1u) return kIOReturnBadArgument;
    args->scalarOutput[0] = val;
    args->scalarOutputCount = 1u;
    return kIOReturnSuccess;
}

IOReturn out_zero_struct(IOExternalMethodArguments *args, uint32_t bytes) noexcept {
    if (!args->structureOutput || args->structureOutputSize < bytes) return kIOReturnBadArgument;
    mem_zero(args->structureOutput, bytes);
    args->structureOutputSize = bytes;
    return kIOReturnSuccess;
}

IOReturn mfb_uc_externalMethod(void *self, uint32_t selector, IOExternalMethodArguments *args,
                               IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    auto *st = uc_state(self);
    if (!st->lock) return kIOReturnNotOpen;
    kpi_IOLockLock(st->lock);
    if (st->closed) {
        kpi_IOLockUnlock(st->lock);
        return kIOReturnNotOpen;
    }

    IOReturn ret = kIOReturnUnsupported;
    switch (selector) {
    case 4u: /* SwapBegin */
        if (st->swaps.open) ret = kIOReturnBusy;
        else if (!args->scalarOutput || args->scalarOutputCount < 1u) ret = kIOReturnBadArgument;
        else ret = out_u64(args, st->swaps.begin());
        break;
    case 5u: /* SwapSubmit */
        ret = handle_swap_submit(st, static_cast<const uint32_t *>(args->structureInput), args->structureInputSize);
        if (ret == kIOReturnSuccess) st->swaps.complete(st->swaps.issued);
        break;
    case 6u: /* SwapWait */
        ret = (!args->scalarInput || args->scalarInputCount < 2u)
                  ? kIOReturnBadArgument
                  : (st->swaps.ready(args->scalarInput[0], args->scalarInput[1]) ? kIOReturnSuccess
                                                                                 : kIOReturnNotReady);
        break;
    case 7u: /* GetID */
        ret = out_u64(args, g_display_id);
        break;
    case 8u: /* GetDisplaySize */
        if (!args->scalarOutput || args->scalarOutputCount < 2u) ret = kIOReturnBadArgument;
        else {
            args->scalarOutput[0] = g_width;
            args->scalarOutput[1] = g_height;
            args->scalarOutputCount = 2u;
            ret = kIOReturnSuccess;
        }
        break;
    case 12u: /* RequestPowerChange */
        if (!args->scalarInput || args->scalarInputCount < 1u) ret = kIOReturnBadArgument;
        else {
            const bool on = args->scalarInput[0] != 0ULL;
            st->powered = on;
            vop2_set_standby(!on);
            ret = kIOReturnSuccess;
        }
        break;
    case 17u: /* SetGammaTable */
        if (!args->structureInput || args->structureInputSize < kGammaTableSize) ret = kIOReturnBadArgument;
        else {
            if (!g_gamma_table) g_gamma_table = static_cast<uint8_t *>(kpi_IOMallocData(kGammaTableSize));
            if (g_gamma_table) {
                mem_copy(g_gamma_table, args->structureInput, kGammaTableSize);
                g_gamma_valid = true;
            }
            ret = kIOReturnSuccess;
        }
        break;
    case 18u: /* IsMainDisplay */
    case 25u: /* GetDigitalOutState (1 = connected) */
        ret = out_u64(args, 1ULL);
        break;
    case 23u: /* SetDigitalOutMode (fixed 1080p60 VIC 16 timing for HDMI-M2) */
        ret = (!args->scalarInput || args->scalarInputCount < 2u) ? kIOReturnBadArgument : kIOReturnSuccess;
        break;
    case 24u: /* GetHDCPDownstreamState */
        ret = out_zero_struct(args, 0x10u);
        break;
    case 27u: /* GetGammaTable */
        if (!args->structureOutput || args->structureOutputSize < kGammaTableSize) ret = kIOReturnBadArgument;
        else {
            if (g_gamma_table && g_gamma_valid) mem_copy(args->structureOutput, g_gamma_table, kGammaTableSize);
            else mem_zero(args->structureOutput, kGammaTableSize);
            args->structureOutputSize = kGammaTableSize;
            ret = kIOReturnSuccess;
        }
        break;
    case 28u: /* GetDotPitch (16.16 DPI = 92 DPI for 24" 1080p) */
    case 90u: /* GetDotPitchFloat */
        ret = out_u64(args, (selector == 28u) ? (92ULL << 16) : static_cast<uint64_t>(u32_to_f32_bits(92u)));
        break;
    case 29u: /* GetDisplayArea */
        if (!args->structureOutput || args->structureOutputSize < 8u) ret = kIOReturnBadArgument;
        else {
            auto *out = static_cast<uint32_t *>(args->structureOutput);
            out[0] = g_width;
            out[1] = g_height;
            args->structureOutputSize = 8u;
            ret = kIOReturnSuccess;
        }
        break;
    case 42u: /* GetExternalMirroringCapability */
        ret = out_zero_struct(args, 0x14u);
        break;
    case 49u: /* SurfaceIsReplaceable */
        ret = out_u64(args, 0ULL);
        break;
    case 51u: /* SetColorRemapMode */
        if (!args->scalarInput || args->scalarInputCount < 1u) ret = kIOReturnBadArgument;
        else {
            g_color_remap_mode = static_cast<uint32_t>(args->scalarInput[0]);
            ret = kIOReturnSuccess;
        }
        break;
    case 52u: /* SwapCancel */
        ret = (!args->scalarInput || !args->scalarInputCount)
                  ? kIOReturnBadArgument
                  : (st->swaps.claim(args->scalarInput[0]) ? kIOReturnSuccess : kIOReturnNotReady);
        break;
    case 67u: /* SPLCGetBrightness */
        ret = out_u64(args, 0x10000ULL);
        break;
    case 72u: /* SetNotify */
        if (!args->scalarInput || args->scalarInputCount < 3u) ret = kIOReturnBadArgument;
        else if (!g_notify_lock) ret = kIOReturnNotReady;
        else {
            kpi_IOLockLock(g_notify_lock);
            ret = g_notify.set_notify(self, args->scalarInput[0], args->scalarInput[1],
                                      static_cast<uint32_t>(args->scalarInput[2]),
                                      [&](void *port, uint64_t cb, uint64_t rf, uint64_t ref[8]) {
                                          kpi_IOUserClient_setAsyncReference64(ref, port, cb, rf, st->owner);
                                      });
            kpi_IOLockUnlock(g_notify_lock);
        }
        break;
    case 74u: /* SupportedFrameInfo */
        if (args->structureOutput && args->structureOutputSize > 0u)
            mem_zero(args->structureOutput, args->structureOutputSize);
        if (args->scalarOutput && args->scalarOutputCount >= 2u) {
            args->scalarOutput[0] = 0ULL;
            args->scalarOutput[1] = 0ULL;
            args->scalarOutputCount = 2u;
        }
        ret = kIOReturnSuccess;
        break;
    case 77u: { /* GetCurrentAbsoluteTime */
        uint64_t ticks = 0ULL;
        asm volatile("mrs %0, cntpct_el0" : "=r"(ticks));
        ret = out_u64(args, ticks);
        break;
    }
    case 79u: { /* GetBlock (0x41 = GetDigitalOutMode) */
        const uint64_t btype = (args->scalarInput && args->scalarInputCount > 0u) ? args->scalarInput[0] : 0ULL;
        if (btype == 0x41ULL && args->structureOutput && args->structureOutputSize >= 8u) {
            mem_zero(args->structureOutput, args->structureOutputSize);
            auto *out32 = static_cast<uint32_t *>(args->structureOutput);
            out32[0] = modes::kColorIdBase;
            out32[1] = modes::kTimingIdBase;
            ret = kIOReturnSuccess;
        } else {
            ret = (btype == 0x41ULL) ? kIOReturnBadArgument : kIOReturnUnsupported;
        }
        break;
    }
    case 81u: /* SwapCancelAll */
        st->swaps.cancel_all();
        ret = kIOReturnSuccess;
        break;
    case 83u: /* DisplayedFbSurface */
        ret = (!args->scalarInput || args->scalarInputCount < 1u || args->scalarInput[0] > 3ULL)
                  ? kIOReturnBadArgument
                  : out_u64(args, st->last_surface_id[args->scalarInput[0]]);
        break;
    case 91u:
    case 92u: /* SwapGetCurrent / SwapCancelAllGetCurrent */
        if (!args->scalarOutput || args->scalarOutputCount < 1u) ret = kIOReturnBadArgument;
        else {
            if (selector == 92u) st->swaps.cancel_all();
            ret = out_u64(args, st->swaps.accepted);
        }
        break;
    case 123u: /* GetScanoutGeometry */
        if (!args->scalarOutput || args->scalarOutputCount < 3u) ret = kIOReturnBadArgument;
        else {
            args->scalarOutput[0] = g_width;
            args->scalarOutput[1] = g_height;
            args->scalarOutput[2] = 0ULL;
            if (args->scalarOutputCount >= 4u) {
                args->scalarOutput[3] = 1ULL;
                args->scalarOutputCount = 4u;
            } else {
                args->scalarOutputCount = 3u;
            }
            ret = kIOReturnSuccess;
        }
        break;
    case 13u: case 20u: case 22u: case 30u: case 31u: case 33u: case 43u: case 44u: case 50u:
    case 53u: case 55u: case 66u: case 68u: case 69u: case 73u: case 78u: case 84u: case 87u:
    case 88u: case 89u:
        ret = kIOReturnSuccess;
        break;
    case 14u: case 15u: case 57u: case 80u: case 82u:
        if (args->scalarOutput && args->scalarOutputCount >= 1u) {
            args->scalarOutput[0] = (selector == 57u) ? static_cast<uint64_t>(g_color_remap_mode) : 0ULL;
            args->scalarOutputCount = 1u;
        }
        ret = kIOReturnSuccess;
        break;
    default:
        ret = kIOReturnUnsupported;
        break;
    }

    kpi_IOLockUnlock(st->lock);
    return ret;
}

IOReturn mfb_newUserClient5(void *self, task_t owning_task, void *sec, uint32_t type, OSDictionary *props,
                            IOUserClient **handler) noexcept {
    if (!handler) return kIOReturnBadArgument;
    klog("[RK3588-HDMI] IOMobileFramebuffer newUserClient(type=%u)\n", type);
    void *mem = kpi_IOMallocData(kUcInstanceSize);
    if (!mem) return kIOReturnNoMemory;
    mem_zero(mem, kUcInstanceSize);
    kpi_IOUserClient_ctor(mem, g_mfb_uc_meta.as_meta());
    install_vptr(mem, g_mfb_uc_vptr);
    kpi_OSMetaClass_instanceConstructed(g_mfb_uc_meta.as_meta());

    auto *uc_svc = static_cast<IOService *>(mem);
    auto *provider = static_cast<IOService *>(self);
    if (!mfb_uc_initWithTask4(mem, owning_task, sec, type, props) || !kpi_IOService_attach(uc_svc, provider) ||
        !kpi_IOService_start(uc_svc, provider)) {
        kpi_IOService_terminate(uc_svc, 0u);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
        return kIOReturnError;
    }
    *handler = static_cast<IOUserClient *>(mem);
    return kIOReturnSuccess;
}

IOReturn mfb_newUserClient4(void *self, task_t owning_task, void *sec, uint32_t type,
                            IOUserClient **handler) noexcept {
    return mfb_newUserClient5(self, owning_task, sec, type, nullptr, handler);
}

void publish_disp0_dt_node() noexcept {
    /* IOMobileFramebuffer.framework counts /arm-io children with device_type="display-subsystem"
     * before matching IOMobileFramebufferLegacy services. */
    if (!kpi_gIODTPlane) return;
    IORegistryEntry *parent = kpi_IOBSDRegistryEntryForDeviceTree("/arm-io");
    if (!parent) return;
    static constexpr char kDevType[] = "display-subsystem";
    static constexpr char kCompat[] = "ravyn,rk3588-display";
    OSData *dt = kpi_OSData_withBytes(kDevType, sizeof(kDevType));
    OSData *compat = kpi_OSData_withBytes(kCompat, sizeof(kCompat));
    IORegistryEntry *entry = (dt && compat) ? kpi_IORegistryEntry_alloc(&kpi_gMetaClass_IORegistryEntry) : nullptr;
    bool ok = false;
    if (entry && kpi_IORegistryEntry_init(entry, nullptr) &&
        kpi_IORegistryEntry_setPropObj(entry, "device_type", reinterpret_cast<OSObject *>(dt)) &&
        kpi_IORegistryEntry_setPropObj(entry, "compatible", reinterpret_cast<OSObject *>(compat))) {
        kpi_IORegistryEntry_setName(entry, "disp0", kpi_gIODTPlane);
        ok = kpi_IORegistryEntry_attachToParent(entry, parent, kpi_gIODTPlane);
    }
    if (entry) kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    if (compat) kpi_OSObject_release(reinterpret_cast<const OSObject *>(compat));
    if (dt) kpi_OSObject_release(reinterpret_cast<const OSObject *>(dt));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(parent));
    if (ok) klog("[RK3588-HDMI] Published /arm-io/disp0 (display-subsystem)\n");
}

void publish_attributes_and_timings(IOService *mfb) noexcept {
    if (OSObject *attr = kpi_OSDictionary_withCapacity(12u)) {
        if (OSObject *prod = kpi_OSDictionary_withCapacity(6u)) {
            dict_set_str(prod, "ManufacturerID", "RDX");
            dict_set_u32(prod, "ProductID", 0x3588u);
            dict_set_u32(prod, "SerialNumber", 1u);
            dict_set_str(prod, "ProductName", "ROCK 5B HDMI0");
            dict_set_u32(prod, "WeekOfManufacture", 1u);
            dict_set_u32(prod, "YearOfManufacture", 2026u);
            dict_set_subdict(attr, "ProductAttributes", prod);
        }
        if (OSObject *chroma = kpi_OSDictionary_withCapacity(3u)) {
            dict_set_subdict(chroma, "Red", make_color_point(41943u, 21627u, 0x10000u));
            dict_set_subdict(chroma, "Green", make_color_point(19661u, 39322u, 0x10000u));
            dict_set_subdict(chroma, "Blue", make_color_point(9830u, 3932u, 0x10000u));
            dict_set_subdict(attr, "Chromaticity", chroma);
        }
        dict_set_subdict(attr, "DefaultWhitePoint", make_color_point(20493u, 21561u, 0x10000u));
        dict_set_bool(attr, "DefaultColorSpaceIsSRGB", true);
        dict_set_bool(attr, "SupportsStandby", true);
        dict_set_bool(attr, "SupportsPQEOTF", false);
        dict_set_u32(attr, "ContinuousFrequencySupport", 0u);
        dict_set_u32(attr, "MaxHorizontalImageSize", 53u);
        dict_set_u32(attr, "MaxVerticalImageSize", 30u);
        dict_set_u32(attr, "NativeFormatHorizontalPixels", g_width);
        dict_set_u32(attr, "NativeFormatVerticalPixels", g_height);
        dict_set_u32(attr, "PreciseAspectRatio",
                     g_height ? static_cast<uint32_t>((static_cast<uint64_t>(g_width) << 16) / g_height) : 0x1C71Cu);
        kpi_IORegistryEntry_setPropObj(mfb, "DisplayAttributes", attr);
        kpi_OSObject_release(attr);
    }
    if (OSObject *tr = kpi_OSDictionary_withCapacity(2u)) {
        dict_set_str(tr, "Upstream", "HDMI");
        dict_set_str(tr, "Downstream", "HDMI");
        kpi_IORegistryEntry_setPropObj(mfb, "Transport", tr);
        kpi_OSObject_release(tr);
    }
    if (OSObject *ms = kpi_OSDictionary_withCapacity(5u)) {
        dict_set_u32(ms, "MaxSrcBufferWidth", 4096u);
        dict_set_u32(ms, "MaxSrcBufferHeight", 2560u);
        dict_set_u32(ms, "MaxSrcRectWidth", 4096u);
        dict_set_u32(ms, "MaxSrcRectTotal", 4096u * 2560u);
        dict_set_u32(ms, "IOMFBMaxCompressedSizeInBytes", 0u);
        kpi_IORegistryEntry_setPropObj(mfb, "IOMFBMaxSrcPixels", ms);
        kpi_OSObject_release(ms);
    }
    if (OSObject *sl = kpi_OSDictionary_withCapacity(4u)) {
        dict_set_u32(sl, "RGBLayer_MinScaleFraction", 2u);
        dict_set_u32(sl, "RGBLayer_MaxScale", cursor::max_scale);
        dict_set_u32(sl, "YUVLayer_MinScaleFraction", 2u);
        dict_set_u32(sl, "YUVLayer_MaxScale", 4u);
        kpi_IORegistryEntry_setPropObj(mfb, "IOMFBScalingLimits", sl);
        kpi_OSObject_release(sl);
    }

    const int av_rc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOAVFamily");
    if (av_rc != 0 ||
        *reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOAVVideoTimingElement) == 0ULL ||
        *reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOAVVideoColorElement) == 0ULL) {
        klog("[RK3588-HDMI] IOAVFamily unavailable (rc=0x%x)\n", av_rc);
        return;
    }

    OSObject *color_arr = kpi_OSArray_withCapacity(1u);
    if (color_arr) {
        if (OSObject *ce = kpi_IOAVVideoColorElement_withCapabilities(2u, 8u, 0u, 0u, 0u, 10u, false, nullptr,
                                                                      nullptr, nullptr, nullptr)) {
            auto *raw = reinterpret_cast<uint8_t *>(ce);
            *reinterpret_cast<uint64_t *>(raw + 0x10u) = modes::kColorIdBase;
            *reinterpret_cast<uint32_t *>(raw + 0x18u) = modes::kColorIdBase;
            kpi_OSArray_setObject(color_arr, ce);
            kpi_OSObject_release(ce);
        }
        kpi_IORegistryEntry_setPropObj(mfb, "ColorElements", color_arr);
    }

    modes::TimingEntry t{};
    t.timing_id = modes::kTimingIdBase;
    t.width = kTiming1080p60.hdisplay;
    t.height = kTiming1080p60.vdisplay;
    t.refresh_mhz = 60000u;
    t.h_blank = kTiming1080p60.htotal - kTiming1080p60.hdisplay;
    t.h_fp = kTiming1080p60.hsync_start - kTiming1080p60.hdisplay;
    t.h_sw = kTiming1080p60.hsync_end - kTiming1080p60.hsync_start;
    t.v_blank = kTiming1080p60.vtotal - kTiming1080p60.vdisplay;
    t.v_fp = kTiming1080p60.vsync_start - kTiming1080p60.vdisplay;
    t.v_sw = kTiming1080p60.vsync_end - kTiming1080p60.vsync_start;
    t.pclk_hz = kTiming1080p60.pclk_hz;
    t.h_positive = true;
    t.v_positive = true;
    t.has_dtd = true;
    t.preferred = true;

    modes::AvTiming td{};
    modes::build_av_timing(t, td, modes::ScanInformation::Unknown);
    OSObject *timing_arr = kpi_OSArray_withCapacity(1u);
    OSObject *pref_arr = kpi_OSArray_withCapacity(1u);
    if (OSObject *te = kpi_IOAVVideoTimingElement_withData(&td, 2u, 4u)) {
        auto *raw = reinterpret_cast<uint8_t *>(te);
        *reinterpret_cast<uint64_t *>(raw + 0x10u) = t.timing_id;
        *reinterpret_cast<uint32_t *>(raw + 0x18u) = 1000u;
        kpi_IOAVVideoTimingElement_setIsPreferred(te, true);
        if (color_arr) kpi_IOAVVideoTimingElement_setColorElements(te, color_arr);
        if (timing_arr) kpi_OSArray_setObject(timing_arr, te);
        if (pref_arr) kpi_OSArray_setObject(pref_arr, te);
        kpi_OSObject_release(te);
    }
    if (timing_arr) {
        kpi_IORegistryEntry_setPropObj(mfb, "TimingElements", timing_arr);
        kpi_OSObject_release(timing_arr);
    }
    if (pref_arr) {
        kpi_IORegistryEntry_setPropObj(mfb, "PreferredTimingElements", pref_arr);
        kpi_OSObject_release(pref_arr);
    }
    if (color_arr) kpi_OSObject_release(color_arr);
}

} // namespace

void set_sw_accel_fb_mapped(bool mapped) noexcept {
    __atomic_store_n(&g_sw_accel_fb_mapped, mapped, __ATOMIC_RELEASE);
    if (mapped && g_fb_pa != 0ULL) {
        /* Ensure VOP2 scans primary Buffer 0 (0x54000000) when software Metal maps MALUM_FB_PRIMARY. */
        vop2_flip_fb(static_cast<uint32_t>(g_fb_pa));
    }
}

bool register_iomfb(IOService *prov, uint32_t width, uint32_t height, uint64_t fb_pa, void *fb_va,
                    uint32_t fb_aperture_bytes) noexcept {
    if (g_mfb_instance || !prov || !fb_va || width == 0u || height == 0u) return false;

    const int krc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
    const bool has_mfb =
        (krc == 0) && (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOMobileFramebufferLegacy) != 0ULL);
    if (!has_mfb) {
        klog("[RK3588-HDMI] IOMobileGraphicsFamily unavailable (rc=0x%x)\n", krc);
        return false;
    }

    g_width = width;
    g_height = height;
    g_stride = width * 4u;
    g_frame_bytes = g_stride * height;
    g_fb_pa = fb_pa;
    g_fb_va = static_cast<uint8_t *>(fb_va);
    g_double_buffered = (fb_aperture_bytes >= kSwapBufOffset + g_frame_bytes);
    g_back_idx = g_double_buffered ? 1u : 0u;

    g_fb_lock = kpi_IOLockAlloc();
    g_notify_lock = kpi_IOLockAlloc();
    g_desktop_shadow = static_cast<uint8_t *>(kpi_IOMallocData(g_frame_bytes));
    g_cursor_pixels = static_cast<uint32_t *>(kpi_IOMallocData(cursor::source_bytes));
    if (!g_fb_lock || !g_notify_lock || !g_desktop_shadow || !g_cursor_pixels) {
        klog("[RK3588-HDMI] IOMFB failed to allocate locks/compositor buffers\n");
        return false;
    }
    mem_copy(g_desktop_shadow, g_fb_va, g_frame_bytes);
    g_desktop_valid = true;
    mem_zero(g_cursor_pixels, cursor::source_bytes);
    g_cursor.pixels = g_cursor_pixels;

    publish_disp0_dt_node();

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool meta_ok =
        g_mfb_uc_meta.init(kFramebufferClientName, &kpi_gMetaClass_IOUserClient, kUcInstanceSize, alloc_null) &&
        g_clcd2_meta.init("AppleCLCD2", &kpi_gMetaClass_IOMobileFramebufferLegacy, kMfbInstanceSize, alloc_null) &&
        g_mfb_meta.init("RavynRk3588MobileFramebuffer", g_clcd2_meta.as_meta(), kMfbInstanceSize, alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!meta_ok) return false;

    g_mfb_uc_vptr = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    g_mfb_vptr = clone_vtable(kpi_vtable_IOMobileFramebufferLegacy, kpi::kVtableSlotsIOMobileFramebufferLegacy);
    if (!g_mfb_uc_vptr || !g_mfb_vptr) return false;

    g_mfb_uc_base_dtor = reinterpret_cast<DtorFn>(g_mfb_uc_vptr[kpi::kSlotDtorD1]);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotDtorD1, mfb_uc_dtor_d1);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotDtorD0, mfb_uc_dtor_d0);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotGetMetaClass, mfb_uc_get_meta);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCInitWithTask4, mfb_uc_initWithTask4);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCClientClose, mfb_uc_clientClose);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCExternalMethod, mfb_uc_externalMethod);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCRegisterNotificationPort, mfb_uc_registerNotificationPort);

    set_vslot(g_mfb_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_mfb_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_mfb_vptr, kpi::kSlotGetMetaClass, mfb_get_meta);
    set_vslot(g_mfb_vptr, kpi::kSlotNewUserClient5, mfb_newUserClient5);
    set_vslot(g_mfb_vptr, kpi::kSlotNewUserClient4, mfb_newUserClient4);
    set_vslot(g_mfb_vptr, kpi::kSlotMfbDisplayWidth, mfb_display_width);
    set_vslot(g_mfb_vptr, kpi::kSlotMfbDisplayHeight, mfb_display_height);
    set_vslot(g_mfb_vptr, kpi::kSlotMfbGetDisplaySize, mfb_get_display_size);
    set_vslot(g_mfb_vptr, kpi::kSlotMfbGetFramebufferId, mfb_get_framebuffer_id);

    g_mfb_instance = kpi_IOMallocData(kMfbInstanceSize);
    if (!g_mfb_instance) return false;
    mem_zero(g_mfb_instance, kMfbInstanceSize);
    auto *mfb = static_cast<IOService *>(g_mfb_instance);
    kpi_IOMobileFramebufferLegacy_ctor(mfb, g_mfb_meta.as_meta());
    install_vptr(mfb, g_mfb_vptr);
    kpi_OSMetaClass_instanceConstructed(g_mfb_meta.as_meta());
    if (!kpi_IOService_init(mfb, nullptr)) {
        g_mfb_instance = nullptr;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mfb));
        return false;
    }

    static constexpr char kUuid[] = "52415659-4E52-4B35-4244-4953504C4159";
    kpi_IORegistryEntry_setName(mfb, "RavynRk3588MobileFramebuffer", nullptr);
    kpi_IORegistryEntry_setPropStr(mfb, "IOName", "display0");
    kpi_IORegistryEntry_setPropStr(mfb, "IOClass", "RavynRk3588MobileFramebuffer");
    kpi_IORegistryEntry_setPropStr(mfb, "IOUserClientClass", kFramebufferClientName);
    kpi_IORegistryEntry_setPropStr(mfb, "IOMFBUUID", kUuid);
    kpi_IORegistryEntry_setPropStr(mfb, "DisplayContainerID", kUuid);
    kpi_IORegistryEntry_setPropU64(mfb, "primary", 0u, 32u);
    kpi_IORegistryEntry_setPropBool(mfb, "external", true);
    kpi_IORegistryEntry_setPropBool(mfb, "dfr", false);
    kpi_IORegistryEntry_setPropBool(mfb, "AppleTV", false);
    kpi_IORegistryEntry_setPropBool(mfb, "NormalModeActive", true);
    kpi_IORegistryEntry_setPropBool(mfb, "IOMFBRGBMultiPlaneSupportKey", false);
    /* Single-layer desktop: WindowServer composites the pointer directly into the Metal surface
     * so software Metal presentation shows both desktop and cursor with zero plane contention. */
    if (OSObject *layers = kpi_OSDictionary_withCapacity(2u)) {
        dict_set_u32(layers, "FullFrameRequired", 0u);
        dict_set_u32(layers, "MaxNumLayers", 1u);
        kpi_IORegistryEntry_setPropObj(mfb, "IOMFBNumLayers", layers);
        kpi_OSObject_release(layers);
    }
    *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(mfb) + 0x1BF0u) = g_width;
    *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(mfb) + 0x1BF4u) = g_height;
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayWidth", g_width, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayHeight", g_height, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "canvas-width", g_width, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "canvas-height", g_height, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "DPTimingModeId", modes::kTimingIdBase, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "DPColorModeId", modes::kColorIdBase, 32u);
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayCount", 1u, 32u);
    kpi_IORegistryEntry_setPropBool(mfb, "MalumDoubleBuffered", g_double_buffered);
    kpi_IORegistryEntry_setPropBool(mfb, "MalumDisplayConnected", true);
    publish_attributes_and_timings(mfb);

    if (!kpi_IOService_attach(mfb, prov) || !kpi_IOService_start(mfb, prov)) {
        kpi_IOService_detach(mfb, prov);
        g_mfb_instance = nullptr;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mfb));
        return false;
    }
    g_display_id = static_cast<uint32_t>(kpi_IORegistryEntry_getRegistryEntryID(mfb));
    if (g_display_id == 0u) g_display_id = 1u;
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayID", g_display_id, 32u);
    kpi_IOService_registerService(mfb, 0u);
    klog("[RK3588-HDMI] IOMobileFramebufferLegacy ONLINE! %ux%u@60Hz dblbuf=%u display-id=%u\n", g_width,
         g_height, g_double_buffered ? 1u : 0u, g_display_id);
    return true;
}

} // namespace malum::rk3588_hdmi
