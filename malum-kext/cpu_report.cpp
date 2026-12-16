/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * One clock domain shared by the four Cortex-A76 cores. XNU accounts for
 * elapsed time on transitions and on reads, including long steady periods.
 */

#include "cpu_report.hpp"

#include "vma2_kpi.hpp"

namespace ravyn::cpu_report {
namespace {

constexpr uint64_t kChannel = 0x5043505500000000ull;             /* PCPU */
constexpr uint64_t kHardwareTicks = (1ull << 56) | (1ull << 48); /* IOReportTypes.h */
constexpr uint16_t kPerformance = 1u << 3;

/* Subscribers keep the original state ordering. A later governor self-test
 * may restrict the available steps to the endpoints of this same range. */
struct Clock {
    dvfs::Table levels;
    IOStateReporter *reporter;
    uint64_t table[kpi::kVtableSlotsIOService + 2];
};
Clock *g_active{};

template <auto method>
IOReturn report(IOService *, IOReportChannelList *list, uint32_t action, void *result, void *destination) {
    auto *clock = __atomic_load_n(&g_active, __ATOMIC_ACQUIRE);
    return clock ? method(reinterpret_cast<IOReporter *>(clock->reporter), list, action, result, destination)
                 : kIOReturnUnsupported;
}

void release(void *object) noexcept {
    if (object) kpi_OSObject_release(static_cast<const OSObject *>(object));
}

bool publish(Clock *clock, IOService *manager, IOService *service, OSData *points,
             uint32_t initial) noexcept {
    if (!kpi_IOService_init(service, nullptr)) return false;
    kpi_IORegistryEntry_setName(service, "RavynCPUClock", nullptr);
    if (!kpi_IOService_attach(service, manager)) return false;

    /* The reporter needs an attached provider's registry ID. Only the new
     * service handles subscriptions. The firmware node retains its methods. */
    IOStateReporter *r = kpi_IOStateReporter_with(service, kPerformance,
                                                  static_cast<int>(clock->levels.count), kHardwareTicks);
    auto *rep = reinterpret_cast<IOReporter *>(r);
    if (r && kpi_IOReporter_addChannel(rep, kChannel, "PCPU") == kIOReturnSuccess &&
        kpi_IOStateReporter_setChannelState(r, kChannel, initial) == kIOReturnSuccess &&
        kpi_IOService_start(service, manager) &&
        kpi_IOReportLegend_addReporterLegend(service, rep, "CPU Stats", "CPU Complex Performance States") ==
            kIOReturnSuccess &&
        kpi_IORegistryEntry_setPropObj(manager, "voltage-states5-sram",
                                       reinterpret_cast<OSObject *>(points))) {
        clock->reporter = r;
        /* Publish only the fully initialized, board-lifetime provider. */
        __atomic_store_n(&g_active, clock, __ATOMIC_RELEASE);
        kpi_IOService_registerService(service, 0u);
        return true;
    }
    release(r);
    kpi_IOService_detach(service, manager);
    return false;
}

} // namespace

bool start(const dvfs::Table &rates, uint32_t current_hz) noexcept {
    if (__atomic_load_n(&g_active, __ATOMIC_ACQUIRE)) return true;
    OperatingPoint points[dvfs::kMaxLevels];
    if (!current_hz || !encode(rates, points)) return false;
    auto *plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    if (!plane) return false;
    auto *manager_entry = kpi_IORegistryEntry_fromPath("/pmgr", plane, nullptr, nullptr, nullptr);
    if (!manager_entry) return false;
    auto *manager = reinterpret_cast<IOService *>(manager_entry);
    auto *data = kpi_OSData_withBytes(points, rates.count * sizeof(OperatingPoint));
    auto *service = kpi_IOService_alloc(&kpi_gMetaClass_IOService);
    auto *clock = static_cast<Clock *>(kpi_IOMallocData(sizeof(Clock)));
    bool ready = false;
    if (service && clock && data) {
        clock->levels = rates;
        mem_copy(clock->table, kpi_vtable_IOService, sizeof(clock->table));
        auto *methods = clock->table + 2;
        set_vslot(methods, kpi::kSlotConfigureReport, report<kpi_IOReporter_configureReport>);
        set_vslot(methods, kpi::kSlotUpdateReport, report<kpi_IOReporter_updateReport>);
        install_vptr(service, methods);
        ready = publish(clock, manager, service, data, dvfs::index_of_rate(rates, current_hz));
        if (!ready) install_vptr(service, kpi_vtable_IOService + 2);
    }
    if (!ready) {
        release(service);
        if (clock) kpi_IOFreeData(clock, sizeof(Clock));
    }
    release(data);
    release(manager_entry);
    return ready;
}

void acknowledged(uint32_t hz) noexcept {
    auto *clock = __atomic_load_n(&g_active, __ATOMIC_ACQUIRE);
    if (clock && hz)
        kpi_IOStateReporter_setChannelState(clock->reporter, kChannel,
                                            dvfs::index_of_rate(clock->levels, hz));
}

} // namespace ravyn::cpu_report
