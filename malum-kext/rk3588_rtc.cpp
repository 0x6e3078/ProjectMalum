// SPDX-License-Identifier: MIT
/* Radxa ROCK 5B (RK3588) HYM8563 Hardware IORTC Driver (I2C6 @ 0xFEC80000, addr 0x51).
 *
 * Verified against Radxa ROCK 5B U-Boot DTB (/i2c@fec80000/rtc@51, pinctrl i2c6m0-xfer) and
 * adapted from MordorMinion's rtc_rk3588.cpp / rtc_boot.cpp + Project Malum's rtc_bcm2712.cpp.
 * Retires any virtual ApplePL031RTC instance before publishing MalumRk3588RTC as "IORTC".
 */

#include "rk3588_i2c.hpp"
#include "rk3588_rtc_hym8563.hpp"
#include "rtc_policy.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_rtc {

namespace {

inline constexpr uint64_t kCruPhys = 0xFD7C0000ULL;
inline constexpr uint64_t kPmu2IocPhys = 0xFD5F4000ULL;
inline constexpr uint64_t kBusIocPhys = 0xFD5F8000ULL;
inline constexpr uint64_t kI2c6Phys = 0xFEC80000ULL;
inline constexpr uint32_t kRtcInstanceSize = 0x200u;
inline constexpr IOOptionBits kTerminateRequired = 0x1u;

using Bus = rk3588_i2c::Master<MmioRegion, kpi_IODelay>;
Bus g_bus{};
Hym8563<Bus> g_chip{g_bus};
IOLock *g_lock = nullptr;

CustomMetaClass g_rtc_meta{};
uint64_t *g_rtc_vptr = nullptr;
IOService *g_rtc_svc = nullptr;
IOService *g_retired_rtcs[8]{};
uint32_t g_retired_count = 0u;
int64_t g_offset_us = 0; /* calendar_us - uptime_us */
rtc::WriteLimiter g_write_limiter{};
rtc::JumpGuard g_jump_guard{};
bool g_ready = false;

int64_t uptime_us() noexcept { return static_cast<int64_t>(now_usec()); }
uint64_t calendar_us() noexcept {
    const int64_t t = uptime_us() + __atomic_load_n(&g_offset_us, __ATOMIC_RELAXED);
    return t > 0 ? static_cast<uint64_t>(t) : 0ULL;
}
void set_calendar(uint64_t secs, uint32_t usecs) noexcept {
    const int64_t cal = static_cast<int64_t>(secs * 1000000ULL + usecs);
    __atomic_store_n(&g_offset_us, cal - uptime_us(), __ATOMIC_RELAXED);
}

bool connect_i2c6() noexcept {
    MmioRegion cru{}, pmu2{}, bus{};
    if (!cru.map(kCruPhys, 0x1000u) || !pmu2.map(kPmu2IocPhys, 0x1000u) || !bus.map(kBusIocPhys, 0x1000u) ||
        !g_bus.regs.map(kI2c6Phys, 0x1000u)) {
        return false;
    }
    /* Ungate I2C6 PCLK + CLK (200 MHz) and mux GPIO0_D0 / GPIO0_C7 to i2c6m0 (func 9 via PMU2=8). */
    cru.wr32(0x828u, 1u << (13u + 16u));
    cru.wr32(0x82cu, 1u << (5u + 16u));
    cru.wr32(0x398u, 1u << (11u + 16u));
    pmu2.wr32(0x08u, 0xF0000000u | (8u << 12));
    pmu2.wr32(0x0cu, 0x000F0000u | 8u);
    bus.wr32(0x14u, 0xF0000000u | (9u << 12));
    bus.wr32(0x18u, 0x000F0000u | 9u);
    g_bus.set_speed(100u);
    return true;
}

void store_time(uint64_t secs, uint32_t usecs) noexcept {
    if (secs > 0xFFFFFFFFULL || usecs >= 1000000u) return;
    set_calendar(secs, usecs);
    const uint64_t now = now_usec();
    const uint32_t epoch = static_cast<uint32_t>(secs + (usecs >= 500000u ? 1u : 0u));
    if (!g_jump_guard.may_store(epoch, now) || !g_write_limiter.should_write(epoch, now)) return;
    if (!g_lock) return;
    kpi_IOLockLock(g_lock);
    const bool ok = g_chip.write(epoch);
    kpi_IOLockUnlock(g_lock);
    if (!ok) {
        klog("[RK3588-RTC] HYM8563 write(%u) failed\n", epoch);
        return;
    }
    g_write_limiter.record(epoch, now);
    if (g_rtc_svc) {
        kpi_IORegistryEntry_setPropU64(g_rtc_svc, "RTCEpochSeconds", epoch, 64u);
        kpi_IORegistryEntry_setPropU64(g_rtc_svc, "RTCPlausible", rtc::epoch_plausible(epoch) ? 1u : 0u, 32u);
    }
    klog("[RK3588-RTC] HYM8563 stored epoch=%u\n", epoch);
}

const OSMetaClass *rtc_getMetaClass(const void *) noexcept { return g_rtc_meta.as_meta(); }
OSObject *rtc_alloc(const OSMetaClass *) noexcept { return nullptr; }
void rtc_dtor_noop(void *) noexcept {}

long rtc_getGMTTimeOfDay(void *) noexcept { return static_cast<long>(calendar_us() / 1000000ULL); }
void rtc_setGMTTimeOfDay(void *, long secs) noexcept {
    if (secs >= 0L) store_time(static_cast<uint64_t>(secs), 0u);
}
/* macOS 27 clock_initialize_calendar() passes/expects nanoseconds in the second parameter. */
void rtc_getUTCTimeOfDay(void *, unsigned long *secs, unsigned int *nanosecs) noexcept {
    const uint64_t t = calendar_us();
    if (secs) *secs = static_cast<unsigned long>(t / 1000000ULL);
    if (nanosecs) *nanosecs = static_cast<unsigned int>((t % 1000000ULL) * 1000ULL);
}
void rtc_setUTCTimeOfDay(void *, unsigned long secs, unsigned int nanosecs) noexcept {
    store_time(static_cast<uint64_t>(secs), nanosecs / 1000u);
}
void rtc_setAlarmEnable(void *, uint32_t) noexcept {}

void retire_virtual_rtcs() noexcept {
    for (uint32_t i = 0u; i < 8u; ++i) {
        OSDictionary *match = kpi_IOService_serviceMatching("IORTC", nullptr);
        if (!match) break;
        IOService *existing = kpi_IOService_copyMatchingService(match);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
        if (!existing) break;
        if (existing == g_rtc_svc) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(existing));
            break;
        }
        klog("[RK3588-RTC] Retiring virtual IORTC %p\n", existing);
        const bool ok = kpi_IOService_terminate(existing, kTerminateRequired);
        if (g_retired_count < 8u) {
            g_retired_rtcs[g_retired_count++] = existing;
        } else {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(existing));
        }
        if (!ok) break;
    }
}

} // namespace

bool register_rtc() noexcept {
    if (g_ready) return true;
    uint32_t en = 1u;
    (void)kpi_PE_parse_boot_argn("malum_rtc", &en, sizeof(en));
    if (en == 0u) return false;
    if (!connect_i2c6()) return false;

    uint32_t chip_epoch = 0u;
    const auto st = g_chip.read(chip_epoch);
    if (st == Hym8563<Bus>::Status::Silent) {
        klog("[RK3588-RTC] HYM8563 @ I2C6 0x51 silent; keeping virtual RTC\n");
        return false;
    }

    g_lock = kpi_IOLockAlloc();
    if (!g_lock) return false;

    const bool plausible = (st == Hym8563<Bus>::Status::Ok) && rtc::epoch_plausible(chip_epoch);
    const uint32_t boot_epoch = plausible ? chip_epoch : rtc::kFloorEpoch;
    if (plausible) g_jump_guard.start(chip_epoch, now_usec());
    set_calendar(boot_epoch, 0u);

    retire_virtual_rtcs();

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool meta_ok = g_rtc_meta.init("MalumRk3588RTC", &kpi_gMetaClass_IORTC, kRtcInstanceSize, rtc_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!meta_ok) return false;

    g_rtc_vptr = clone_vtable(kpi_vtable_IORTC, kpi::kVtableSlotsIORTC);
    if (!g_rtc_vptr) return false;
    set_vslot(g_rtc_vptr, kpi::kSlotDtorD1, rtc_dtor_noop);
    set_vslot(g_rtc_vptr, kpi::kSlotDtorD0, rtc_dtor_noop);
    set_vslot(g_rtc_vptr, kpi::kSlotGetMetaClass, rtc_getMetaClass);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcGetGMTTimeOfDay, rtc_getGMTTimeOfDay);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcSetGMTTimeOfDay, rtc_setGMTTimeOfDay);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcGetUTCTimeOfDay, rtc_getUTCTimeOfDay);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcSetUTCTimeOfDay, rtc_setUTCTimeOfDay);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcSetAlarmEnable, rtc_setAlarmEnable);

    void *obj = kpi_IOMallocData(kRtcInstanceSize);
    if (!obj) return false;
    mem_zero(obj, kRtcInstanceSize);
    auto *svc = static_cast<IOService *>(obj);
    kpi_IORTC_ctor(svc, g_rtc_meta.as_meta());
    install_vptr(svc, g_rtc_vptr);
    kpi_OSMetaClass_instanceConstructed(g_rtc_meta.as_meta());

    IOService *resources = kpi_IOService_getResourceService();
    if (!kpi_IOService_init(svc, nullptr) || !resources || !kpi_IOService_attach(svc, resources)) {
        kpi_IOFreeData(obj, kRtcInstanceSize);
        return false;
    }

    kpi_IORegistryEntry_setName(svc, "MalumRk3588RTC", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "MalumRk3588RTC");
    kpi_IORegistryEntry_setPropU64(svc, "RTCEpochSeconds", boot_epoch, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "RTCPlausible", plausible ? 1u : 0u, 32u);
    kpi_IOService_start(svc, resources);
    kpi_IOService_registerService(svc, 0u);
    kpi_IOService_publishResource("IORTC", reinterpret_cast<OSObject *>(svc));

    g_rtc_svc = svc;
    g_ready = true;
    kpi_clock_initialize_calendar();
    klog("[RK3588-RTC] ONLINE! HYM8563 I2C6 IORTC epoch=%u (%s)\n", boot_epoch,
         plausible ? "chip" : (st == Hym8563<Bus>::Status::Stopped ? "VL/stopped -> floor" : "implausible -> floor"));
    return true;
}

} // namespace malum::rk3588_rtc
