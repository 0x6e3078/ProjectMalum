// SPDX-License-Identifier: MIT
// An IOMobileFramebufferLegacy service, from 0x6e3078's for the ROCK 5B (pull request #57), which follows
// the Raspberry Pi 5's. Private vtable slots, object offsets and SwapSubmit layout are specific to 26B131.
#include "rk3588_iomfb.hpp"
#include "rk3588_scanout.hpp"

namespace malum::rk3588_hdmi {
namespace {
namespace modes = display::modes;
constexpr unsigned g_width = kMode.width, g_height = kMode.height;
constexpr unsigned cursor_layer = 1;
bool connected;
inline constexpr uint32_t kMfbInstanceSize = 0x2000u;
inline constexpr uint32_t kUcInstanceSize = 0x280u;
inline constexpr uint32_t kUcStateOffset = 0x180u;
inline constexpr char kFramebufferClientName[] = "IOMobileFramebufferMalumUserClient";

struct MfbUcState {
    task_t owner;
    IOLock *lock;
    bool closed, asleep;
    Receipts swaps;
    uint32_t last_surface_id[2];
    uint32_t background;
    IOSurfaceRoot *root;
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
uint32_t g_display_id = 1;
const OSMetaClass *mfb_get_meta(const void *) noexcept {
    return g_mfb_meta.as_meta();
}
const OSMetaClass *mfb_uc_get_meta(const void *) noexcept {
    return g_mfb_uc_meta.as_meta();
}
OSObject *alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
uint32_t mfb_display_width(const void *) noexcept {
    return g_width;
}
uint32_t mfb_display_height(const void *) noexcept {
    return g_height;
}
void mfb_get_display_size(const void *, uint32_t *w, uint32_t *h) noexcept {
    if (w) *w = g_width;
    if (h) *h = g_height;
}
uint32_t mfb_get_framebuffer_id(const void *) noexcept {
    return g_display_id;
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

IOReturn mfb_uc_registerNotificationPort(void *self, void *port, uint32_t type, uint32_t) noexcept {
    auto *st = uc_state(self);
    if (!st->lock) return kIOReturnNotOpen;
    kpi_IOLockLock(st->lock);
    const auto rc = register_port(self, port, type, st->closed);
    kpi_IOLockUnlock(st->lock);
    return rc;
}

// An owner-scoped lookup retains the surface and its map until the copy finishes.
// Only single-plane, word-aligned BGRA is accepted. No physical buffer is exported.
struct Mapping {
    IOSurface *surface = nullptr;
    IOMemoryMap *map = nullptr;
    ~Mapping() {
        if (map) kpi_OSObject_release(reinterpret_cast<OSObject *>(map));
        if (surface) kpi_OSObject_release(reinterpret_cast<OSObject *>(surface));
    }
    bool lookup(MfbUcState &st, uint32_t sid) noexcept {
        if (!st.root) {
            auto *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
            if (!match) return false;
            st.root = reinterpret_cast<IOSurfaceRoot *>(kpi_IOService_copyMatchingService(match));
            kpi_OSObject_release(reinterpret_cast<OSObject *>(match));
            if (!st.root) return false;
        }
        surface = kpi_IOSurfaceRoot_lookupSurface(st.root, sid, st.owner);
        return surface != nullptr;
    }
    bool read(MfbUcState &st, uint32_t sid, Layer &layer, bool pointer) noexcept {
        if ((!surface && !lookup(st, sid)) || kpi_IOSurface_getPixelFormat(surface) != 0x42475241 ||
            kpi_IOSurface_getBytesPerElement(surface) != 4)
            return false;
        auto *memory = kpi_IOSurface_getMemoryDescriptor(surface);
        const auto row = kpi_IOSurface_getBytesPerRow(surface);
        if (!memory || row % 4 || row > 65536 || kpi_IOMemoryDescriptor_getLength(memory) > (256u << 20))
            return false;
        map = kpi_IOMemoryDescriptor_map(memory, 0);
        if (!map) return false;
        layer.pixels = reinterpret_cast<const uint32_t *>(kpi_IOMemoryMap_getVirtualAddress(map));
        layer.stride = row / 4;
        return layer.valid(kpi_IOSurface_getWidth(surface), kpi_IOSurface_getHeight(surface),
                           kpi_IOMemoryDescriptor_getLength(memory), pointer);
    }
    // The GPU draws whole surfaces on the whole screen, in any size and format that it knows.
    bool whole(const Layer &l) const noexcept {
        return !l.from.x && !l.from.y && uint64_t(l.from.width) == kpi_IOSurface_getWidth(surface) &&
               uint64_t(l.from.height) == kpi_IOSurface_getHeight(surface) && !l.to.x && !l.to.y &&
               l.to.width == int(kMode.width) && l.to.height == int(kMode.height);
    }
};

IOReturn submit(void *self, MfbUcState &st, const IOExternalMethodArguments &args) noexcept {
    if (!args.structureInput || args.structureInputSize != 0x6e0) return kIOReturnBadArgument;
    uint32_t in[0x158 / 4];
    mem_copy(in, args.structureInput, sizeof(in));
    const auto updates = in[0x14c / 4], disabled = in[0x150 / 4], ticket = in[0x98 / 4];
    if (!supported(updates, disabled)) {
        static bool logged;
        if (!__atomic_exchange_n(&logged, true, __ATOMIC_RELAXED))
            klog("[RK3588-HDMI] swap with layers %x off %x not supported\n", updates, disabled);
        return kIOReturnUnsupported;
    }
    if (!st.swaps.claim(ticket)) return kIOReturnNotReady;
    Mapping mappings[2]{};
    Frame frame{};
    frame.background = updates & kBackgroundUpdate ? background_pixel(in[0x154 / 4]) : st.background;
    // A new color shows at once only while there is no desktop over it.
    frame.desktop.updated = frame.background != st.background && !st.last_surface_id[0];
    uint32_t ids[2]{};
    for (unsigned i = 0; i < 2; i++) {
        if (!(updates & (1u << i))) continue;
        auto &layer = i ? frame.pointer : frame.desktop;
        layer.updated = true;
        if (disabled & (1u << i)) continue;
        ids[i] = in[0x9c / 4 + i];
        mem_copy(&layer.from, in + 0xac / 4 + 4 * i, sizeof(Rect));
        mem_copy(&layer.to, in + 0x10c / 4 + 4 * i, sizeof(Rect));
        if (!i) {
            if (!ids[0] || !mappings[0].lookup(st, ids[0])) return kIOReturnBadArgument;
            continue;
        }
        if (ids[i] && mappings[i].read(st, ids[i], layer, true)) continue;
        // Hide a pointer that can't be read, the desktop of this swap still counts.
        layer.pixels = nullptr;
    }
    uint64_t ticks = 0;
    IOReturn rc = kIOReturnUnsupported;
    if (ids[0] && mappings[0].whole(frame.desktop)) {
        // The pointer doesn't wait for the GPU.
        Frame pointer{};
        pointer.pointer = frame.pointer;
        if (pointer.pointer.updated) {
            if ((rc = present(pointer, ticks)) != kIOReturnSuccess) return rc;
            st.last_surface_id[1] = ids[1];
            frame.pointer.updated = false;
        }
        rc = offer(ids[0], frame.turn, ticks);
    }
    if (rc == kIOReturnUnsupported) {
        if (ids[0] && !mappings[0].read(st, ids[0], frame.desktop, false)) return kIOReturnBadArgument;
        rc = present(frame, ticks);
    }
    if (rc != kIOReturnSuccess) return rc;
    st.background = frame.background;
    for (unsigned i = 0; i < 2; i++)
        if (updates & (1u << i)) st.last_surface_id[i] = ids[i];
    st.swaps.complete();
    note_frame(self, ticket, in[0] | (uint64_t(in[1]) << 32), ticks);
    return rc;
}

void mfb_uc_dtor_d1(void *self) noexcept {
    auto *st = uc_state(self);
    notify_forget(self);
    if (st->root) kpi_OSObject_release(reinterpret_cast<OSObject *>(st->root));
    if (st->lock) kpi_IOLockFree(st->lock);
    g_mfb_uc_base_dtor(self);
}
void mfb_uc_dtor_d0(void *self) noexcept {
    mfb_uc_dtor_d1(self);
    kpi_IOFreeData(self, kUcInstanceSize);
}

bool mfb_uc_initWithTask4(void *self, task_t task, void *sec, uint32_t type, OSDictionary *props) noexcept {
    if (!kpi_IOUserClient_initWithTask4(self, task, sec, type, props)) return false;
    auto *st = uc_state(self);
    mem_zero(st, sizeof(*st));
    st->background = background_pixel(0);
    st->owner = task;
    st->lock = kpi_IOLockAlloc();
    return st->lock != nullptr;
}

IOReturn mfb_uc_clientClose(void *self) noexcept {
    auto *st = uc_state(self);
    if (st->lock) {
        kpi_IOLockLock(st->lock);
        st->closed = true;
        st->swaps.open = false;
        if (st->asleep) power_picture(true);
        st->asleep = false;
        kpi_IOLockUnlock(st->lock);
    }
    notify_forget(self);
    return kpi_IOService_terminate(static_cast<IOService *>(self), 0) ? kIOReturnSuccess : kIOReturnError;
}
IOReturn out_u64(IOExternalMethodArguments *args, uint64_t val) noexcept {
    if (!args->scalarOutput || args->scalarOutputCount < 1u) return kIOReturnBadArgument;
    args->scalarOutput[0] = val;
    args->scalarOutputCount = 1u;
    return kIOReturnSuccess;
}

IOReturn mfb_uc_externalMethod(void *self, uint32_t selector, IOExternalMethodArguments *args,
                               IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    const auto uid = kpi_kauth_getuid();
    if (uid != 0 && uid != 88) return kIOReturnNotPrivileged;
    auto *st = uc_state(self);
    if (!st->lock) return kIOReturnNotOpen;

    if (args->structureInputDescriptor || args->structureOutputDescriptor) return kIOReturnUnsupported;
    kpi_IOLockLock(st->lock);
    if (st->closed) {
        kpi_IOLockUnlock(st->lock);
        return kIOReturnNotOpen;
    }

    IOReturn ret = kIOReturnUnsupported;
    switch (selector) {
    case 4u: /* SwapBegin */
        if (st->swaps.open)
            ret = kIOReturnBusy;
        else if (!args->scalarOutput || args->scalarOutputCount < 1u)
            ret = kIOReturnBadArgument;
        else
            ret = out_u64(args, st->swaps.begin());
        break;
    case 5u: /* SwapSubmit */
        ret = submit(self, *st, *args);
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
        if (!args->scalarOutput || args->scalarOutputCount < 2u)
            ret = kIOReturnBadArgument;
        else {
            args->scalarOutput[0] = g_width;
            args->scalarOutput[1] = g_height;
            args->scalarOutputCount = 2u;
            ret = kIOReturnSuccess;
        }
        break;

    case 12u: /* RequestPowerChange */
        if (!args->scalarInput || args->scalarInputCount < 1u)
            ret = kIOReturnBadArgument;
        else {
            st->asleep = !args->scalarInput[0];
            power_picture(!st->asleep);
            ret = kIOReturnSuccess;
        }
        break;
    case 18u:
        ret = out_u64(args, 1);
        break;
    case 25u:
        ret = out_u64(args, __atomic_load_n(&connected, __ATOMIC_ACQUIRE));
        break;
    case 23u:
        if (!args->scalarInput || args->scalarInputCount < 2)
            ret = kIOReturnBadArgument;
        else if (args->scalarInput[0] == modes::kColorIdBase && args->scalarInput[1] == modes::kTimingIdBase)
            ret = __atomic_load_n(&connected, __ATOMIC_ACQUIRE) ? kIOReturnSuccess : kIOReturnOffline;
        break;
    case 29u: /* GetDisplayArea */
        if (!args->structureOutput || args->structureOutputSize < 8u)
            ret = kIOReturnBadArgument;
        else {
            auto *out = static_cast<uint32_t *>(args->structureOutput);
            out[0] = g_width;
            out[1] = g_height;
            args->structureOutputSize = 8u;
            ret = kIOReturnSuccess;
        }
        break;
    case 49u: /* SurfaceIsReplaceable */
        ret = out_u64(args, 0ULL);
        break;
    case 52u: /* SwapCancel */
        ret = (!args->scalarInput || !args->scalarInputCount)
                  ? kIOReturnBadArgument
                  : (st->swaps.claim(args->scalarInput[0]) ? kIOReturnSuccess : kIOReturnNotReady);
        break;
    case 69u: { /* SwapSetColorMatrix */
        uint64_t in[kColorMatrixBytes / 8];
        if (!args->structureInput || args->structureInputSize != sizeof(in)) {
            ret = kIOReturnBadArgument;
            break;
        }
        mem_copy(in, args->structureInput, sizeof(in));
        ret = leaves_colors_alone(in) ? kIOReturnSuccess : kIOReturnUnsupported;
        break;
    }
    case 72u:
    case 73u:
    case 74u:
        ret = frame_method(self, st->owner, selector, args);
        break;

    case 77u:
        ret = out_u64(args, kpi_mach_absolute_time());
        break;
    case 79u: { /* GetBlock (0x41 = GetDigitalOutMode) */
        const uint64_t btype =
            (args->scalarInput && args->scalarInputCount > 0u) ? args->scalarInput[0] : 0ULL;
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
        st->swaps.open = false;
        ret = kIOReturnSuccess;
        break;
    case 83u: /* DisplayedFbSurface */
        ret = (!args->scalarInput || args->scalarInputCount < 1u || args->scalarInput[0] > 1ULL)
                  ? kIOReturnBadArgument
                  : out_u64(args, st->last_surface_id[args->scalarInput[0]]);
        break;
    case 91u:
    case 92u: /* SwapGetCurrent / SwapCancelAllGetCurrent */
        if (!args->scalarOutput || args->scalarOutputCount < 1u)
            ret = kIOReturnBadArgument;
        else {
            if (selector == 92u) st->swaps.open = false;
            ret = out_u64(args, st->swaps.accepted);
        }
        break;
    case 123u: /* GetScanoutGeometry */
        if (!args->scalarOutput || args->scalarOutputCount < 3u)
            ret = kIOReturnBadArgument;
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

    default:
        break;
    }
    kpi_IOLockUnlock(st->lock);
    return ret;
}
IOReturn mfb_newUserClient5(void *self, task_t owning_task, void *sec, uint32_t type, OSDictionary *props,
                            IOUserClient **handler) noexcept {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    const auto uid = kpi_kauth_getuid();
    if (!owning_task || (uid != 0 && uid != 88)) return kIOReturnNotPrivileged;
    void *mem = kpi_IOMallocData(kUcInstanceSize);
    if (!mem) return kIOReturnNoMemory;
    mem_zero(mem, kUcInstanceSize);
    kpi_IOUserClient_ctor(mem, g_mfb_uc_meta.as_meta());
    install_vptr(mem, g_mfb_uc_vptr);
    kpi_OSMetaClass_instanceConstructed(g_mfb_uc_meta.as_meta());

    auto *uc_svc = static_cast<IOService *>(mem);
    auto *provider = static_cast<IOService *>(self);
    const bool attached =
        mfb_uc_initWithTask4(mem, owning_task, sec, type, props) && kpi_IOService_attach(uc_svc, provider);
    if (!attached || !kpi_IOService_start(uc_svc, provider)) {
        if (attached) kpi_IOService_detach(uc_svc, provider);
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

bool publish_attributes_and_timings(IOService *mfb) noexcept {
    if (OSObject *tr = kpi_OSDictionary_withCapacity(2)) {
        dict_set_str(tr, "Upstream", "HDMI");
        dict_set_str(tr, "Downstream", "HDMI");
        kpi_IORegistryEntry_setPropObj(mfb, "Transport", tr);
        kpi_OSObject_release(tr);
    }

    // IOAV element IDs at 0x10/0x18 and IOMFB size below follow the 26B131 service.
    const int av_rc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOAVFamily");
    if (av_rc != 0 ||
        *reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOAVVideoTimingElement) == 0ULL ||
        *reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOAVVideoColorElement) == 0ULL) {
        klog("[RK3588-HDMI] IOAVFamily unavailable (rc=0x%x)\n", av_rc);
        return false;
    }

    bool color = false, timing = false;
    OSObject *color_arr = kpi_OSArray_withCapacity(1u);
    if (color_arr) {
        if (OSObject *ce = kpi_IOAVVideoColorElement_withCapabilities(2u, 8u, 0u, 0u, 0u, 10u, false, nullptr,
                                                                      nullptr, nullptr, nullptr)) {
            auto *raw = reinterpret_cast<uint8_t *>(ce);
            *reinterpret_cast<uint64_t *>(raw + 0x10u) = modes::kColorIdBase;
            *reinterpret_cast<uint32_t *>(raw + 0x18u) = modes::kColorIdBase;
            color = kpi_OSArray_setObject(color_arr, ce);
            kpi_OSObject_release(ce);
        }
        color = color && kpi_IORegistryEntry_setPropObj(mfb, "ColorElements", color_arr);
    }

    const auto &t = kMode;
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
        if (timing_arr) timing = kpi_OSArray_setObject(timing_arr, te);
        if (pref_arr) kpi_OSArray_setObject(pref_arr, te);
        kpi_OSObject_release(te);
    }
    if (timing_arr) {
        timing = timing && kpi_IORegistryEntry_setPropObj(mfb, "TimingElements", timing_arr);
        kpi_OSObject_release(timing_arr);
    }
    if (pref_arr) {
        kpi_IORegistryEntry_setPropObj(mfb, "PreferredTimingElements", pref_arr);
        kpi_OSObject_release(pref_arr);
    }
    if (color_arr) kpi_OSObject_release(color_arr);
    return color && timing;
}

} // namespace

bool register_iomfb(IOService *prov) noexcept {
    if (!prov || g_mfb_instance) return false;
    const int krc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
    const bool has_mfb =
        (krc == 0) &&
        (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOMobileFramebufferLegacy) != 0ULL);
    if (!has_mfb) {
        klog("[RK3588-HDMI] IOMobileGraphicsFamily unavailable (rc=0x%x)\n", krc);
        return false;
    }

    if (!init_notifications()) return false;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!mod) return false;
    const bool meta_ok =
        g_mfb_uc_meta.init(kFramebufferClientName, &kpi_gMetaClass_IOUserClient, kUcInstanceSize,
                           alloc_null) &&
        g_clcd2_meta.init("AppleCLCD2", &kpi_gMetaClass_IOMobileFramebufferLegacy, kMfbInstanceSize,
                          alloc_null) &&
        g_mfb_meta.init("MalumRk3588MobileFramebuffer", g_clcd2_meta.as_meta(), kMfbInstanceSize, alloc_null);
    if (kpi_OSMetaClass_postModLoad(mod) != 0 || !meta_ok) return false;

    g_mfb_uc_vptr = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    g_mfb_vptr =
        clone_vtable(kpi_vtable_IOMobileFramebufferLegacy, kpi::kVtableSlotsIOMobileFramebufferLegacy);
    if (!g_mfb_uc_vptr || !g_mfb_vptr) {
        if (g_mfb_uc_vptr) kpi_IOFreeData(g_mfb_uc_vptr - 2, (2 + kpi::kVtableSlotsIOUserClient) * 8);
        if (g_mfb_vptr) kpi_IOFreeData(g_mfb_vptr - 2, (2 + kpi::kVtableSlotsIOMobileFramebufferLegacy) * 8);
        return false;
    }

    g_mfb_uc_base_dtor = reinterpret_cast<DtorFn>(g_mfb_uc_vptr[kpi::kSlotDtorD1]);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotDtorD1, mfb_uc_dtor_d1);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotDtorD0, mfb_uc_dtor_d0);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotGetMetaClass, mfb_uc_get_meta);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCInitWithTask4, mfb_uc_initWithTask4);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCClientClose, mfb_uc_clientClose);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCExternalMethod, mfb_uc_externalMethod);
    set_vslot(g_mfb_uc_vptr, kpi::kSlotUCRegisterNotificationPort, mfb_uc_registerNotificationPort);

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
    if (!kpi_IOMobileFramebufferLegacy_init(mfb, nullptr)) {
        g_mfb_instance = nullptr;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mfb));
        return false;
    }

    static constexpr char kUuid[] = "8F5376FD-951C-40C0-A937-55A246B2D28B";
    kpi_IORegistryEntry_setName(mfb, "MalumRk3588MobileFramebuffer", nullptr);
    kpi_IORegistryEntry_setPropStr(mfb, "IOName", "display0");
    kpi_IORegistryEntry_setPropStr(mfb, "IOClass", "MalumRk3588MobileFramebuffer");
    kpi_IORegistryEntry_setPropStr(mfb, "IOUserClientClass", kFramebufferClientName);
    kpi_IORegistryEntry_setPropStr(mfb, "IOMFBUUID", kUuid);
    kpi_IORegistryEntry_setPropStr(mfb, "DisplayContainerID", kUuid);
    kpi_IORegistryEntry_setPropU64(mfb, "primary", 0u, 32u);
    kpi_IORegistryEntry_setPropBool(mfb, "external", true);
    kpi_IORegistryEntry_setPropBool(mfb, "dfr", false);
    kpi_IORegistryEntry_setPropBool(mfb, "AppleTV", false);
    kpi_IORegistryEntry_setPropBool(mfb, "NormalModeActive", true);
    kpi_IORegistryEntry_setPropBool(mfb, "IOMFBRGBMultiPlaneSupportKey", false);
    /* QuartzCore reads CursorPlane as a layer index. Without it WindowServer draws the pointer into its pictures. */
    kpi_IORegistryEntry_setPropU64(mfb, "CursorPlane", cursor_layer, 32u);
    if (OSObject *layers = kpi_OSDictionary_withCapacity(2u)) {
        dict_set_u32(layers, "FullFrameRequired", 0u);
        dict_set_u32(layers, "MaxNumLayers", 2u);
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
    kpi_IORegistryEntry_setPropBool(mfb, "MalumDoubleBuffered", true);
    kpi_IORegistryEntry_setPropBool(mfb, "MalumDisplayConnected", true);
    const bool attached = publish_attributes_and_timings(mfb) && kpi_IOService_attach(mfb, prov);
    if (!attached || !kpi_IOService_start(mfb, prov)) {
        if (attached) kpi_IOService_detach(mfb, prov);
        g_mfb_instance = nullptr;
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mfb));
        return false;
    }
    g_display_id = static_cast<uint32_t>(kpi_IORegistryEntry_getRegistryEntryID(mfb));
    if (g_display_id == 0u) g_display_id = 1u;
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayID", g_display_id, 32u);
    __atomic_store_n(&connected, true, __ATOMIC_RELEASE);
    kpi_IOService_registerService(mfb, 0);
    klog("[RK3588-HDMI] IOMobileFramebuffer registered id=%u\n", g_display_id);
    return true;
}

void connection_changed(bool online) noexcept {
    if (__atomic_exchange_n(&connected, online, __ATOMIC_ACQ_REL) == online) return;
    kpi_IORegistryEntry_setPropBool(g_mfb_instance, "MalumDisplayConnected", online);
    kpi_IORegistryEntry_setPropBool(g_mfb_instance, "NormalModeActive", online);
    notify_connection(online);
}
} // namespace malum::rk3588_hdmi
