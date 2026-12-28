/* RP1 MSI-X routing for the 40-pin header and Apple's xHCI driver.
 * Ported from Pectin (github.com/Cosmo/pectin, 60541f9; shared router from PR #19 0fdb947) by Cosmo;
 * used with permission. */
#include "rp1_msi.hpp"
#include "header_controller.hpp"
#include "malum_platform.hpp"
#include "rp1_endpoint.hpp"

namespace malum::rp1::msi {
namespace {
constexpr unsigned kTableOffset = 0x410000, kApbsOffset = 0x108000;
constexpr uint64_t kSpiRelaySet = 0x77770008;
constexpr uint32_t kBusNumbers = 0x18, kDefaultBuses = 0x10100, kLinkReady = 0x30;
constexpr uint32_t kWin0PciLo = 0x400c, kWin0PciHi = 0x4010, kWin0BaseLimit = 0x4070;
constexpr uint32_t kMsixEnabled = 1u << 31, kMsixFunctionMask = 1u << 30, kMsixSizeMask = 0x7ff;

MmioRegion g_bridge, g_table, g_mip;
unsigned g_count;
uint64_t g_active;
uint64_t g_window;

bool relay(unsigned vector, bool enabled) noexcept {
    register uint64_t call __asm__("x0") = kSpiRelaySet;
    register uint64_t id __asm__("x1") = intid(vector);
    register uint64_t on __asm__("x2") = enabled;
    __asm__ volatile("hvc #0" : "+r"(call) : "r"(id), "r"(on) : "memory");
    return call == 0;
}
} // namespace

bool prepare(uint64_t base) noexcept {
    IOLock *lock = configuration_lock();
    if (!base || !lock) return false;
    platform::ScopedIoLock held(lock);
    if (g_count) return g_window == base;
    MmioRegion host;
    if (!host.map(platform::kPcie2RcBase, 0x10000) ||
        (host.rd32(kPcieMiscPcieStatus) & kLinkReady) != kLinkReady)
        return false;
    const uint32_t buses = host.rd32(kBusNumbers);
    if (buses && buses != kDefaultBuses) return false;
    Access endpoint(host);
    const auto cap = endpoint.msix();
    if (!cap) return false;
    const uint32_t control = endpoint.read(cap);
    if ((control & (kMsixEnabled | kMsixFunctionMask)) || endpoint.read(cap + 4) != 0) return false;
    const unsigned entries = ((control >> 16) & kMsixSizeMask) + 1;
    const auto bar0 = endpoint.read(0x10) & ~15u, bar1 = endpoint.read(0x14) & ~15u;
    if (entries <= header::source(5) || entries > vectorCount || bar1 != host.rd32(kWin0PciLo) ||
        host.rd32(kWin0PciHi) || bar0 - bar1 != kTableOffset ||
        (host.rd32(kWin0BaseLimit) >> 20) < (kTableOffset >> 20) ||
        !g_table.map(base + kTableOffset, 0x1000) || !g_bridge.map(base + kApbsOffset, 0x1000) ||
        !g_mip.map(mipBase, mipSize))
        return false;
    for (unsigned i = 0; i < entries; ++i)
        if (g_bridge.rd32(apbs::config(i)) & apbs::enable) return false;
    // The DT supplies a distinct 4 KiB inbound aperture for MIP0. Keep BAR2 and BAR4..6 intact.
    if (!map_message_window(host)) return false;
    for (unsigned i = 0; i < entries; ++i)
        g_table.wr32(msix::control(i), msix::masked);
    if (!(g_table.rd32(msix::control(0)) & msix::masked)) return false;
    endpoint.write(cap, endpoint.read(cap) | kMsixEnabled);
    if (!(endpoint.read(cap) & kMsixEnabled)) return false;
    g_window = base;
    g_count = entries;
    return true;
}

bool route(unsigned line, unsigned vector, Trigger trigger, unsigned lines) noexcept {
    IOLock *lock = configuration_lock();
    if (!lock) return false;
    platform::ScopedIoLock held(lock);
    if (line >= g_count || vector >= vectorCount || (g_active & (1ull << vector))) return false;
    // Same EL2 relay registration as other BCM2712 GIC sources.
    if (!relay(vector, true)) return false;
    if (!program(g_table, g_bridge, g_mip, g_count, line, vector, trigger, lines)) {
        relay(vector, false);
        return false;
    }
    g_active |= 1ull << vector;
    return true;
}

void acknowledge(unsigned line) noexcept {
    g_bridge.wr32(apbs::set + apbs::config(line), apbs::iack);
}
} // namespace malum::rp1::msi

namespace malum::header {
bool Interrupts::prepare(uint64_t base) noexcept {
    if (!rp1::msi::prepare(base)) return false;
    auto *entry = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/arm-io/rp1-msi"));
    if (!entry) return false;
    nub = reinterpret_cast<IOService *>(const_cast<OSObject *>(
        kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService")));
    return nub != nullptr;
}

bool Interrupts::route(unsigned vector, IOInterruptHandlerFn handler, void *argument) noexcept {
    if (vector > 5 || !nub || (enabled & bit(vector))) return false;
    auto *owner = reinterpret_cast<OSObject *>(nub);
    if (kpi_IOService_registerInterrupt(nub, static_cast<int>(vector), owner, handler, argument))
        return false;
    if (kpi_IOService_enableInterrupt(nub, static_cast<int>(vector))) {
        kpi_IOService_unregisterInterrupt(nub, static_cast<int>(vector));
        return false;
    }
    // Header sources are level-triggered: re-arm only after the handler has removed the condition.
    if (!rp1::msi::route(source(vector), vector, rp1::msi::Trigger::level)) {
        kpi_IOService_disableInterrupt(nub, static_cast<int>(vector));
        kpi_IOService_unregisterInterrupt(nub, static_cast<int>(vector));
        return false;
    }
    enabled |= bit(vector);
    return true;
}
} // namespace malum::header
