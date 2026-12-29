// SPDX-License-Identifier: MIT
/* From MordorMinion/ProjectMalum (d07dd2f, d2f6a9c). The registration follows rtc_bcm2712.cpp. */

#include "rtc_boot.hpp"
#include "rtc_rk3588.hpp"
#include "platform_helpers.hpp"
#include "vma2_kpi.hpp"

namespace malum::rtc {

namespace {

inline constexpr uint32_t kInstanceSize = 0x200u;

CustomMetaClass g_meta{};
uint64_t *g_vptr = nullptr;
IOService *g_svc = nullptr;
IOLock *g_lock = nullptr; /* serializes calendar writes and store_thread state */
int64_t g_offset_us = 0;  /* calendar time minus uptime; atomic for lockless reads */
bool g_has_time = false;  /* false until the chip had a plausible date or macOS set the calendar */
bool g_store_wanted = false, g_storing = false;
JumpGuard g_jump_guard{};

int64_t uptime_us() noexcept {
    return static_cast<int64_t>(now_usec());
}

uint64_t calendar_us() noexcept {
    if (!__atomic_load_n(&g_has_time, __ATOMIC_ACQUIRE)) return 0u;
    const int64_t t = __atomic_load_n(&g_offset_us, __ATOMIC_RELAXED) + uptime_us();
    return t > 0 ? static_cast<uint64_t>(t) : 0u;
}

/* Any user can trigger calendar sync repeatedly, and each write stops the chip briefly, so skip redundant
 * writes within a minute when the calendar offset barely moved. */
void store_time() noexcept {
    static int64_t stored_offset_us = 0;
    static uint64_t stored_at_us = 0u;
    constexpr int64_t kCloseUs = 20000;
    constexpr uint64_t kAgainUs = 60000000u;
    const int64_t offset_us = __atomic_load_n(&g_offset_us, __ATOMIC_RELAXED);
    const int64_t moved_us = offset_us - stored_offset_us;
    if (stored_at_us && now_usec() - stored_at_us < kAgainUs && moved_us < kCloseUs && moved_us > -kCloseUs)
        return;
    const int64_t utc_us = offset_us + uptime_us();
    if (utc_us < 1000000 || utc_us > 0xFFFFFFFFll * 1000000) return;
    /* PCF8563 8.10: the first tick comes about 0.5 s after the start, so rounding up would run ahead. */
    const auto epoch = static_cast<uint32_t>(utc_us / 1000000);
    if (!g_jump_guard.may_store(epoch, now_usec())) return;
    stored_at_us = 0u;
    if (!store_chip(epoch)) return;
    klog("[MALUM-RTC] the clock chip is set to %u\n", epoch);
    stored_offset_us = offset_us;
    stored_at_us = now_usec();
    kpi_IORegistryEntry_setPropU64(g_svc, "RTCEpochSeconds", epoch, 64u);
}

void store_thread(void *) noexcept {
    for (;; store_time()) {
        const platform::ScopedIoLock lock(g_lock);
        g_storing = g_store_wanted;
        g_store_wanted = false;
        if (!g_storing) break;
    }
    kpi_IOExitThread();
}

/* macOS has set or corrected its calendar. Read it under the lock so the newer of two calls wins,
 * then write the chip asynchronously since writing and confirming a tick takes ~1 s. */
void calendar_changed() noexcept {
    {
        const platform::ScopedIoLock lock(g_lock);
        unsigned long secs = 0u;
        uint32_t microsecs = 0u;
        kpi_clock_get_calendar_microtime(&secs, &microsecs);
        const int64_t uptime = uptime_us();
        if (secs > 0xFFFFFFFFull) return;
        __atomic_store_n(&g_offset_us, static_cast<int64_t>(secs * 1000000ull + microsecs) - uptime,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&g_has_time, true, __ATOMIC_RELEASE);
        if (!g_svc) return;
        g_store_wanted = true;
        if (g_storing) return;
        g_storing = true;
    }
    if (kpi_IOCreateThread(store_thread, nullptr)) return;
    {
        const platform::ScopedIoLock lock(g_lock);
        g_storing = false;
    }
    klog("[MALUM-RTC] no thread to set the clock chip, it stays as it is until the next correction\n");
}

const OSMetaClass *get_meta_class(const void *) noexcept {
    return g_meta.as_meta();
}
OSObject *alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}
void destroy(void *obj) noexcept {
    kpi_IOFreeData(obj, kInstanceSize);
}
long get_gmt(void *) noexcept {
    return static_cast<long>(calendar_us() / 1000000u);
}
/* XNU calls the two setters after it has set its own calendar. */
void set_gmt(void *, long) noexcept {
    calendar_changed();
}
/* The interface's names say microseconds, but macOS 27 means nanoseconds: clock_initialize_calendar() divides by 1000. */
void get_utc(void *, unsigned long *secs, unsigned int *nanosecs) noexcept {
    const uint64_t t = calendar_us();
    if (secs) *secs = static_cast<unsigned long>(t / 1000000u);
    if (nanosecs) *nanosecs = static_cast<unsigned int>(t % 1000000u * 1000u);
}
void set_utc(void *, unsigned long, unsigned int) noexcept {
    calendar_changed();
}
// No wake alarm is wired into this driver. Leave the alarm registers alone.
void set_alarm_enable(void *, uint32_t) noexcept {}

} // namespace

bool start_clock() noexcept {
    if (g_svc) return true;
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources) return false;

    const ChipTime chip = read_chip();
    if (chip.state == ChipState::Absent) {
        return false;
    }

    const StartTime start = choose_start(chip.state == ChipState::Valid ? chip.epoch : 0u);
    if (start.from == StartTime::From::Chip) {
        g_jump_guard.start(chip.epoch, chip.at_us);
    } else if (chip.state == ChipState::Valid && chip.epoch) {
        klog("[MALUM-RTC] the clock chip's %u is outside the plausible range; reporting unset clock\n",
             chip.epoch);
    }

    {
        void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
        if (!mod) return false;
        const bool ok = g_meta.init("MalumBootRTC", &kpi_gMetaClass_IORTC, kInstanceSize, alloc_null);
        if (kpi_OSMetaClass_postModLoad(mod) != 0 || !ok) return false;
    }
    g_lock = kpi_IOLockAlloc();
    if (!g_lock) return false;
    g_vptr = clone_vtable(kpi_vtable_IORTC, kpi::kVtableSlotsIORTC);
    void *obj = g_vptr ? kpi_IOMallocData(kInstanceSize) : nullptr;
    const auto cleanup = [] {
        if (g_vptr) kpi_IOFreeData(g_vptr - 2, (kpi::kVtableSlotsIORTC + 2) * sizeof(uint64_t));
        g_vptr = nullptr;
        kpi_IOLockFree(g_lock);
        g_lock = nullptr;
        return false;
    };
    if (!obj) return cleanup();
    set_vslot(g_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_vptr, kpi::kSlotDtorD0, destroy);
    set_vslot(g_vptr, kpi::kSlotGetMetaClass, get_meta_class);
    set_vslot(g_vptr, kpi::kSlotRtcGetGMTTimeOfDay, get_gmt);
    set_vslot(g_vptr, kpi::kSlotRtcSetGMTTimeOfDay, set_gmt);
    set_vslot(g_vptr, kpi::kSlotRtcGetUTCTimeOfDay, get_utc);
    set_vslot(g_vptr, kpi::kSlotRtcSetUTCTimeOfDay, set_utc);
    set_vslot(g_vptr, kpi::kSlotRtcSetAlarmEnable, set_alarm_enable);

    mem_zero(obj, kInstanceSize);
    auto *svc = static_cast<IOService *>(obj);
    kpi_IORTC_ctor(svc, g_meta.as_meta());
    install_vptr(svc, g_vptr);
    kpi_OSMetaClass_instanceConstructed(g_meta.as_meta());
    if (!kpi_IOService_init(svc, nullptr) || !kpi_IOService_attach(svc, resources)) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(svc));
        return cleanup();
    }
    kpi_IORegistryEntry_setName(svc, "MalumBootRTC", nullptr);
    kpi_IORegistryEntry_setPropU64(svc, "RTCFromChip", start.from == StartTime::From::Chip, 32u);

    if (start.from == StartTime::From::Chip) {
        __atomic_store_n(&g_offset_us,
                         static_cast<int64_t>(start.epoch * 1000000ull) - static_cast<int64_t>(chip.at_us),
                         __ATOMIC_RELAXED);
        __atomic_store_n(&g_has_time, true, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&g_offset_us, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_has_time, false, __ATOMIC_RELEASE);
    }

    if (!kpi_IOService_start(svc, resources)) {
        kpi_IOService_detach(svc, resources);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(svc));
        klog("[MALUM-RTC] failed to start MalumBootRTC\n");
        return cleanup();
    }
    {
        const platform::ScopedIoLock lock(g_lock);
        g_svc = svc;
    }
    kpi_IOService_registerService(svc, 0u);
    kpi_IOService_publishResource("IORTC", reinterpret_cast<OSObject *>(svc));
    if (start.from == StartTime::From::Chip) {
        kpi_clock_initialize_calendar();
        klog("[MALUM-RTC] clock starts at %u from the HYM8563 chip\n", start.epoch);
    } else {
        klog("[MALUM-RTC] HYM8563 has no valid date; clock stays unset until macOS sets the time\n");
    }
    return true;
}

} // namespace malum::rtc
