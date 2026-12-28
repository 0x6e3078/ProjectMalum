/* Ported from Pectin (github.com/Cosmo/pectin, 3d9cc19) by Cosmo; used with permission.
 *
 * Raspberry Pi 5 power button (J2 / on-board) -> native macOS power key.
 *
 * Publishes `MalumPi5PowerButton`, an IOHIDEventService subclass built the same way as the stock
 * AppleVirtualPlatformButtons in the 26B131 kernel collection (same overridden slots, resolved and
 * cross-checked by gen_vma2_kpi.py; same primary usage; same IOHIDEvent). Its own IOWorkLoop
 * samples PWR_GPIO (gio bank 0 line 20, active low) with an IOTimerEventSource, debounces it
 * (pwrbtn_bcm2712.hpp) and dispatches one Consumer/Power keyboard event per real edge: down when
 * the button goes down, up when it comes back up. loginwindow decides what a press means, exactly
 * as for a Mac's power button (hold ~1.5 s for the shut-down dialog). The PMIC's long-press hard
 * power-off does not involve this pin and is unaffected.
 *
 * Malum keeps its pin setup: gpio20 is muxed to GPIO with its pull-up and made an input, because
 * sdio's boot-time gio writes run first. Boot-args: pi5_pwrbtn=0 off, 1 on (default), 2 observe
 * (log and count, no HID events); pi5_pwrbtn_debounce_ms (10..200, 50); pi5_pwrbtn_poll_ms (5..25, 20).
 */

#include "pwrbtn_bcm2712.hpp"
#include "board_info.hpp"
#include "radio_pins.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::pwrbtn {

namespace {

constexpr const char *kFamily = "com.apple.iokit.IOHIDFamily";
constexpr const char *kClassName = "MalumPi5PowerButton";
constexpr uint32_t kTimerOnWorkLoop = 0xffu; /* kIOTimerEventSourceOptionsPriorityWorkLoop */
constexpr uint32_t kMaxBaseClassSize = 0x400u;
constexpr uint32_t kExtraInstanceBytes = 0x10u;
constexpr uint32_t kPullUp = 2u;

/* Heap-allocated: static RW stays at one pointer. */
struct State {
    Mode mode;
    uint32_t poll_ms;
    uint32_t debounce_ms;
    MmioRegion gio;
    Debouncer deb;
    PressStats stats;
    CustomMetaClass meta;
    uint64_t *vptr;
    void *svc;
    IOWorkLoop *wl;
    IOTimerEventSource *timer;
};
State *g_st = nullptr;

/* ---- MalumPi5PowerButton vtable overrides (the slots AppleVirtualPlatformButtons overrides) ---- */
OSObject *no_factory(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}
const OSMetaClass *svc_getMetaClass(const void *) noexcept {
    return g_st->meta.as_meta();
}
IOWorkLoop *svc_getWorkLoop(const void *) noexcept {
    return g_st->wl;
}
uint32_t svc_getPrimaryUsagePage(void *) noexcept {
    return kHidPageConsumer;
}
uint32_t svc_getPrimaryUsage(void *) noexcept {
    return kHidUsageConsumerControl;
}
/* Current debounced state on request (AppleVirtualPlatformButtons::copyEvent does the same with its
 * latched state). The returned event is owned by the caller. */
IOHIDEvent *svc_copyEvent(void *, uint32_t type, IOHIDEvent *matching, uint32_t) noexcept {
    const bool has = matching != nullptr;
    const uint32_t page =
        has ? static_cast<uint32_t>(kpi_IOHIDEvent_getIntegerValue(matching, kHidFieldKeyboardUsagePage, 0u))
            : 0u;
    const uint32_t usage =
        has ? static_cast<uint32_t>(kpi_IOHIDEvent_getIntegerValue(matching, kHidFieldKeyboardUsage, 0u))
            : 0u;
    if (!copy_event_matches(type, has, page, usage)) return nullptr;
    const HidKeyEvent k = power_key_event(__atomic_load_n(&g_st->deb.reported_pressed, __ATOMIC_RELAXED));
    return kpi_IOHIDEvent_keyboardEvent(kpi_mach_absolute_time(), k.page, k.usage, k.down, 0u);
}
bool svc_handleStart(void *self, IOService *provider) noexcept {
    return g_st->wl != nullptr && kpi_IOHIDEventService_handleStart(self, provider);
}

uint64_t us_to_abs(uint64_t us) noexcept {
    uint64_t abs = 0ULL;
    kpi_nanoseconds_to_absolutetime(us * 1000ULL, &abs);
    return abs;
}

void report(Edge e, uint64_t edge_us) noexcept {
    g_st->stats.on_edge(e, edge_us);
    const bool down = (e == Edge::Press);
    kpi_IORegistryEntry_setPropBool(g_st->svc, "ButtonDown", down);
    kpi_IORegistryEntry_setPropU64(g_st->svc, "PressCount", g_st->stats.presses, 32u);
    if (!down) kpi_IORegistryEntry_setPropU64(g_st->svc, "LastHoldMs", g_st->stats.last_hold_ms, 64u);
    if (g_st->mode == Mode::On) {
        const HidKeyEvent k = power_key_event(down);
        IOHIDEvent *ev = kpi_IOHIDEvent_keyboardEvent(us_to_abs(edge_us), k.page, k.usage, k.down, 0u);
        if (ev) {
            kpi_IOHIDEventService_dispatchEvent(g_st->svc, ev, 0u);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(ev));
        } else {
            klog("[MALUM-PWRBTN] IOHIDEvent::keyboardEvent returned NULL (%s not reported)\n",
                 down ? "press" : "release");
        }
    }
    if (down) {
        klog("[MALUM-PWRBTN] power button DOWN (#%u)%s\n", g_st->stats.presses,
             g_st->mode == Mode::On ? " -> HID Consumer/Power down" : " (observe only)");
    } else {
        klog("[MALUM-PWRBTN] power button UP after %llu ms%s\n", g_st->stats.last_hold_ms,
             g_st->mode == Mode::On ? " -> HID Consumer/Power up" : " (observe only)");
    }
}

/* Runs on the service's own work loop, like AppleVirtualPlatformButtons' event sources. */
void poll_tick(OSObject *, IOTimerEventSource *timer) noexcept {
    const uint32_t data = g_st->gio.rd32(gio_reg(kPwrGpioBank, kGioRegData));
    const bool was_armed = g_st->deb.armed;
    uint64_t edge_us = 0ULL;
    const Edge e = g_st->deb.step(level_is_pressed(data), now_usec(), &edge_us);
    if (!was_armed && g_st->deb.armed) {
        kpi_IORegistryEntry_setPropBool(g_st->svc, "Armed", true);
        klog("[MALUM-PWRBTN] PWR_GPIO idle high: armed\n");
    }
    if (e != Edge::None) report(e, edge_us);
    (void)kpi_IOTimerEventSource_setTimeoutMS(timer, g_st->poll_ms);
}

/* gpio20 -> GPIO function with pull-up (pwr_button_pins), then input. */
void configure_pin() noexcept {
    const bool is_d0 = board::is_bcm2712_d0(mbox::board_revision());
    MmioRegion pc;
    /* D0 pinctrl@7d504100 is 0x20 bytes; reading C0 pull_off=0x20 on D0 causes an AXI SError. */
    if (pc.map(kPinctrlBase, is_d0 ? 0x20u : kPinctrlSize)) {
        const PinFields &f = is_d0 ? kPin20D0 : kPin20C0;
        const uint32_t mux0 = pc.rd32(f.mux_off), pull0 = pc.rd32(f.pull_off);
        (void)radio::update_pins(pc, f.mux_off, 0xFu << f.mux_shift, 0u);
        (void)radio::update_pins(pc, f.pull_off, 0x3u << f.pull_shift, kPullUp << f.pull_shift);
        klog("[MALUM-PWRBTN] pinctrl gpio20 (%s): fsel %u->0 pull %u->%u (2 = up)\n", is_d0 ? "D0" : "C0",
             pin_fsel(f, mux0), pin_pull(f, pull0), pin_pull(f, pc.rd32(f.pull_off)));
    } else {
        klog("[MALUM-PWRBTN] warning: pinctrl map failed, relying on firmware pull-up\n");
    }
    /* Runs after sdio's boot-time gio writes; nothing writes gio bank 0 afterwards */
    const uint32_t iodir = gio_reg(kPwrGpioBank, kGioRegIodir);
    (void)radio::update_pins(g_st->gio, iodir, kPwrGpioBit, kPwrGpioBit);
}

bool make_class() noexcept {
    const int krc = kpi_OSKextLoadKextWithIdentifier(kFamily);
    const uint32_t base = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOHIDEventService);
    if (krc != 0 || base == 0u || base > kMaxBaseClassSize) {
        klog("[MALUM-PWRBTN] IOHIDFamily load rc=0x%x, IOHIDEventService size 0x%x: not starting\n", krc,
             base);
        return false;
    }
    const uint32_t size = ((base + 15u) & ~15u) + kExtraInstanceBytes;
    void *mod = kpi_OSMetaClass_preModLoad(kFamily);
    if (!mod) {
        klog("[MALUM-PWRBTN] IOHIDFamily preModLoad failed\n");
        return false;
    }
    const bool meta_ok = g_st->meta.init(kClassName, &kpi_gMetaClass_IOHIDEventService, size, no_factory);
    const int post_rc = kpi_OSMetaClass_postModLoad(mod);
    if (!meta_ok || post_rc != 0) {
        klog("[MALUM-PWRBTN] metaclass init=%u postModLoad rc=0x%x\n", meta_ok ? 1u : 0u, post_rc);
        return false;
    }
    g_st->vptr = clone_vtable(kpi_vtable_IOHIDEventService, kpi::kVtableSlotsIOHIDEventService);
    if (!g_st->vptr) return false;
    set_vslot(g_st->vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_st->vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_st->vptr, kpi::kSlotGetMetaClass, svc_getMetaClass);
    set_vslot(g_st->vptr, kpi::kSlotHidSvcGetWorkLoop, svc_getWorkLoop);
    set_vslot(g_st->vptr, kpi::kSlotHidSvcHandleStart, svc_handleStart);
    set_vslot(g_st->vptr, kpi::kSlotHidSvcGetPrimaryUsagePage, svc_getPrimaryUsagePage);
    set_vslot(g_st->vptr, kpi::kSlotHidSvcGetPrimaryUsage, svc_getPrimaryUsage);
    set_vslot(g_st->vptr, kpi::kSlotHidSvcCopyEvent, svc_copyEvent);

    void *obj = kpi_IOMallocData(size);
    if (!obj) return false;
    mem_zero(obj, size);
    kpi_IOHIDEventService_ctor(obj, g_st->meta.as_meta());
    install_vptr(obj, g_st->vptr);
    kpi_OSMetaClass_instanceConstructed(g_st->meta.as_meta());
    if (!kpi_IOHIDEventService_init(obj, nullptr)) {
        klog("[MALUM-PWRBTN] IOHIDEventService::init failed\n");
        return false;
    }
    g_st->svc = obj;
    return true;
}

} // namespace

bool register_power_button() noexcept {
    if (g_st) return g_st->svc != nullptr;
    int arg = 1;
    const Mode mode = parse_mode(kpi_PE_parse_boot_argn("pi5_pwrbtn", &arg, sizeof(arg)), arg);
    if (mode == Mode::Off) {
        klog("[MALUM-PWRBTN] disabled (pi5_pwrbtn=0): PWR_GPIO not touched\n");
        return false;
    }
    g_st = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    if (!g_st) return false;
    mem_zero(g_st, sizeof(State));
    g_st->mode = mode;
    int deb = 0, poll = 0;
    g_st->debounce_ms = clamp_u32(kpi_PE_parse_boot_argn("pi5_pwrbtn_debounce_ms", &deb, sizeof(deb)), deb,
                                  kDefaultDebounceMs, kMinDebounceMs, kMaxDebounceMs);
    g_st->poll_ms = clamp_u32(kpi_PE_parse_boot_argn("pi5_pwrbtn_poll_ms", &poll, sizeof(poll)), poll,
                              kDefaultPollMs, kMinPollMs, kMaxPollMs);
    g_st->deb.reset(static_cast<uint64_t>(g_st->debounce_ms) * 1000ULL);

    if (!g_st->gio.map(kGioBase, kGioSize)) {
        klog("[MALUM-PWRBTN] failed to map gio @ 0x%llx\n", kGioBase);
        return false;
    }
    configure_pin();
    const uint32_t data = g_st->gio.rd32(gio_reg(kPwrGpioBank, kGioRegData));
    const uint32_t iodir = g_st->gio.rd32(gio_reg(kPwrGpioBank, kGioRegIodir));
    if (!bus_reads_valid(data, iodir)) {
        klog("[MALUM-PWRBTN] gio reads all-ones (block not reachable): not starting\n");
        return false;
    }
    if (!line_is_input(iodir)) {
        klog("[MALUM-PWRBTN] PWR_GPIO (gio 20) is still an output (IODIR=0x%08x): not starting\n", iodir);
        return false;
    }
    klog("[MALUM-PWRBTN] PWR_GPIO gio 20 input, level %s (DATA=0x%08x), debounce %u ms, poll %u ms, %s\n",
         level_is_pressed(data) ? "LOW (pressed)" : "high (released)", data, g_st->debounce_ms, g_st->poll_ms,
         g_st->mode == Mode::On ? "HID power key" : "observe only (pi5_pwrbtn=2)");

    if (!make_class()) return false;
    IOService *resources = kpi_IOService_getResourceService();
    g_st->wl = kpi_IOWorkLoop_workLoop();
    g_st->timer = g_st->wl ? kpi_IOTimerEventSource_create(kTimerOnWorkLoop,
                                                           reinterpret_cast<OSObject *>(g_st->svc), poll_tick)
                           : nullptr;
    if (!resources || !g_st->timer ||
        kpi_IOWorkLoop_addEventSource(g_st->wl, reinterpret_cast<IOEventSource *>(g_st->timer)) !=
            kIOReturnSuccess) {
        klog("[MALUM-PWRBTN] work loop / timer setup failed\n");
        return false;
    }

    auto *svc = static_cast<IOService *>(g_st->svc);
    kpi_IORegistryEntry_setName(svc, kClassName, nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", kClassName);
    kpi_IORegistryEntry_setPropStr(svc, "Product", "Raspberry Pi Power Button");
    kpi_IORegistryEntry_setPropStr(svc, "Manufacturer", "Raspberry Pi");
    kpi_IORegistryEntry_setPropBool(svc, "Built-In", true);
    kpi_IORegistryEntry_setPropStr(svc, "GPIO", "gio 20 PWR_GPIO (active low, PMIC)");
    kpi_IORegistryEntry_setPropU64(svc, "DebounceMs", g_st->debounce_ms, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "PollMs", g_st->poll_ms, 32u);
    kpi_IORegistryEntry_setPropStr(svc, "Mode", g_st->mode == Mode::On ? "hid" : "observe");
    kpi_IORegistryEntry_setPropBool(svc, "Armed", false);
    kpi_IORegistryEntry_setPropBool(svc, "ButtonDown", false);
    kpi_IORegistryEntry_setPropU64(svc, "PressCount", 0u, 32u);

    /* IOHIDEventService::start runs handleStart, takes getWorkLoop(), publishes the HID properties
     * and registers the service (kIOServiceAsynchronous) itself. */
    if (!kpi_IOService_attach(svc, resources) || !kpi_IOHIDEventService_start(svc, resources)) {
        klog("[MALUM-PWRBTN] IOHIDEventService::start failed\n");
        return false;
    }
    (void)kpi_IOTimerEventSource_setTimeoutMS(g_st->timer, g_st->poll_ms);
    klog("[MALUM-PWRBTN] %s published (IOHIDEventService, usage page 0x%x/0x%x, key 0x%x/0x%x)\n", kClassName,
         kHidPageConsumer, kHidUsageConsumerControl, kHidPageConsumer, kHidUsagePower);
    return true;
}

} // namespace malum::pwrbtn
