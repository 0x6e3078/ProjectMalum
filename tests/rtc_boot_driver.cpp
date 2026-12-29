// SPDX-License-Identifier: MIT
/* Exercise RTC registration without PL031: absent chip, unset chip, valid chip, and failing IOKit calls. */
#include "rtc_boot.hpp"
#include "rtc_rk3588.hpp"
#include "vma2_kpi.hpp"
#include <cstdlib>
#include <string_view>

using namespace malum;
struct malum::OSMetaClass {
    uint64_t vtable;
};
namespace {
std::string_view mode;
int resources;
bool attached, started, registered, published, calendar, destroyed, terminated_any;
IOService *published_svc = nullptr;
unsigned long calendar_secs;
uint32_t calendar_us;
void check(bool ok) {
    if (!ok) std::abort();
}
} // namespace

uint64_t uptime_us = 1000000;
struct {
    uint32_t epoch;
    int writes;
} chip;

rtc::ChipTime rtc::read_chip() noexcept {
    if (mode == "absent") return {rtc::ChipState::Absent, 0u, 0u};
    if (mode == "old") return {rtc::ChipState::Valid, 946684800u, uptime_us};
    if (mode == "valid") return {rtc::ChipState::Valid, 1798500000u, uptime_us};
    return {rtc::ChipState::Unset, 0u, uptime_us};
}
bool rtc::store_chip(uint32_t epoch) noexcept {
    chip = {epoch, chip.writes + 1};
    uptime_us += 5000;
    return true;
}

extern "C" {
void kpi_IOSleep(unsigned ms) {
    uptime_us += ms * 1000;
}
void *kpi_IOCreateThread(IOThreadFunc run, void *arg) {
    run(arg);
    return &resources;
}
void kpi_IOExitThread() {}
IOLock *kpi_IOLockAlloc() {
    return reinterpret_cast<IOLock *>(&resources);
}
void kpi_IOLockFree(IOLock *) {}
void kpi_IOLockLock(IOLock *) {}
void kpi_IOLockUnlock(IOLock *) {}
const OSMetaClass kpi_gMetaClass_IORTC{1};
const uint64_t kpi_vtable_OSMetaClass[320]{}, kpi_vtable_IORTC[2 + kpi::kVtableSlotsIORTC]{};
void *kpi_OSMetaClass_preModLoad(const char *) {
    return &resources;
}
int kpi_OSMetaClass_postModLoad(void *) {
    return 0;
}
void kpi_OSMetaClass_ctor(OSMetaClass *, const char *, const OSMetaClass *, unsigned) {}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
void *kpi_IOMallocData(size_t n) {
    return std::malloc(n);
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}
void kpi_clock_get_uptime(uint64_t *out) {
    *out = uptime_us * 1000;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) {
    *out = t;
}
void malum_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
IOService *kpi_IOService_getResourceService() {
    return reinterpret_cast<IOService *>(&resources);
}
void kpi_IORTC_ctor(IOService *, const OSMetaClass *) {}
void kpi_IORegistryEntry_setName(void *, const char *, const IORegistryPlane *) {}
bool kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, unsigned) {
    return true;
}
bool kpi_IOService_init(IOService *, OSDictionary *) {
    return mode != "init";
}
bool kpi_IOService_attach(IOService *, IOService *) {
    return attached = mode != "attach";
}
void kpi_IOService_detach(IOService *, IOService *) {
    check(attached);
    attached = false;
}
bool kpi_IOService_start(IOService *, IOService *) {
    check(attached);
    return started = mode != "start";
}
OSDictionary *kpi_IOService_serviceMatching(const char *, OSDictionary *) {
    terminated_any = true; /* must never hunt and retire foreign IORTC services */
    return nullptr;
}
IOService *kpi_IOService_copyMatchingService(OSDictionary *) {
    terminated_any = true;
    return nullptr;
}
bool kpi_IOService_terminate(IOService *, IOOptionBits) {
    terminated_any = true;
    return false;
}
void kpi_OSObject_release(const OSObject *p) {
    check(!attached && !destroyed);
    auto *table = *static_cast<const uint64_t *const *>(static_cast<const void *>(p));
    reinterpret_cast<void (*)(void *)>(table[kpi::kSlotDtorD0])(
        const_cast<void *>(static_cast<const void *>(p)));
    destroyed = true;
}
void kpi_IOService_registerService(IOService *, IOOptionBits) {
    registered = true;
}
void kpi_IOService_publishResource(const char *, OSObject *obj) {
    check(registered);
    published = true;
    published_svc = reinterpret_cast<IOService *>(obj);
}
void kpi_clock_initialize_calendar() {
    check(published);
    calendar = true;
}
void kpi_clock_get_calendar_microtime(unsigned long *secs, uint32_t *us) {
    *secs = calendar_secs;
    *us = calendar_us;
}
}

int main(int argc, char **argv) {
    check(argc == 2);
    mode = argv[1];
    const bool ok = mode == "old" || mode == "unset" || mode == "valid";
    check(rtc::start_clock() == ok);
    check(!terminated_any);
    check(attached == ok && registered == ok && published == ok);
    check(calendar == (mode == "valid"));
    if (mode == "absent") {
        check(!destroyed && !published_svc);
        return 0;
    }
    check(destroyed != ok);
    if (!ok) return 0;

    check(published_svc != nullptr);
    auto *table = *static_cast<uint64_t *const *>(static_cast<void *>(published_svc));
    const auto get_gmt = reinterpret_cast<long (*)(void *)>(table[kpi::kSlotRtcGetGMTTimeOfDay]);
    const auto get_utc = reinterpret_cast<void (*)(void *, unsigned long *, unsigned int *)>(
        table[kpi::kSlotRtcGetUTCTimeOfDay]);
    const auto set_utc =
        reinterpret_cast<void (*)(void *, unsigned long, unsigned int)>(table[kpi::kSlotRtcSetUTCTimeOfDay]);

    unsigned long s = 999;
    unsigned int ns = 999;
    if (mode == "old" || mode == "unset") {
        /* Chip had no date: honestly report 0 instead of inventing an old floor date. */
        check(get_gmt(published_svc) == 0);
        get_utc(published_svc, &s, &ns);
        check(s == 0 && ns == 0);
    } else {
        check(get_gmt(published_svc) == 1798500000L);
        get_utc(published_svc, &s, &ns);
        check(s == 1798500000UL && ns == 0);
    }

    /* Once macOS sets the calendar, the driver updates its offset and writes the chip. */
    calendar_secs = 1798501234UL;
    calendar_us = 750000u;
    set_utc(published_svc, calendar_secs, 750000000u);
    /* The chip ticks half a second after its start, so the fraction is dropped and not rounded. */
    check(chip.writes == 1 && chip.epoch == 1798501234u);
    check(get_gmt(published_svc) >= 1798501234L);
    return 0;
}
