/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "header_controller.hpp"
#include "malum_platform.hpp"
#include "rp1_endpoint.hpp"

namespace ravyn::header {
bool Interrupts::prepare(uint64_t base) noexcept {
    auto *entry = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/arm-io/rp1-msi"));
    if (!entry) return false;
    nub = reinterpret_cast<IOService *>(const_cast<OSObject *>(
        kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService")));
    MmioRegion host;
    if (!nub || !host.map(platform::kPcie2RcBase, 0x10000) || (host.rd32(0x4068) & 0x30) != 0x30 ||
        (host.rd32(0x18) && host.rd32(0x18) != 0x10100))
        return false;
    rp1::Access endpoint(host);
    const auto cap = endpoint.msix();
    if (!cap || (endpoint.read(cap) & 0xc0000000) || endpoint.read(cap + 4) != 0) return false;
    const unsigned entries = ((endpoint.read(cap) >> 16) & 2047) + 1;
    const auto bar0 = endpoint.read(0x10) & ~15u, bar1 = endpoint.read(0x14) & ~15u;
    if (entries <= source(5) || entries > 64 || bar1 != host.rd32(0x400c) || host.rd32(0x4010) ||
        bar0 - bar1 != 0x410000 || (host.rd32(0x4070) >> 20) < 4 || !table.map(base + 0x410000, 0x1000) ||
        !apbs.map(base + 0x108000, 0x1000) || !mip.map(0x1000130000ull, 0xc0))
        return false;
    for (unsigned i = 0; i < entries; ++i)
        if (apbs.rd32(8 + 4 * i) & 1) return false;
    // The DT supplies a distinct 4 KiB inbound aperture for MIP0.
    // 4 KiB has a special size code (0x1c). Keep BAR2 and BAR4..6 intact.
    if (host.rd32(0x40ec) || host.rd32(0x40f0) || host.rd32(0x4124) || host.rd32(0x4128)) return false;
    host.wr32(0x40f0, 0xff);
    host.wr32(0x40ec, 0xfffff01c);
    host.wr32(0x4128, 0x10);
    host.wr32(0x4124, 0x130001);
    if (host.rd32(0x40ec) != 0xfffff01c || host.rd32(0x40f0) != 0xff || host.rd32(0x4128) != 0x10 ||
        host.rd32(0x4124) != 0x130001)
        return false;
    for (unsigned i = 0; i < entries; ++i)
        table.wr32(16 * i + 12, 1);
    if (!(table.rd32(12) & 1)) return false;
    host.wr32(0x8000 + cap, endpoint.read(cap) | 0x80000000u);
    return (endpoint.read(cap) & 0x80000000u) != 0u;
}

bool Interrupts::route(unsigned vector, IOInterruptHandlerFn handler, void *argument) noexcept {
    if (vector > 5 || !nub || (enabled & bit(vector))) return false;
    const unsigned line = source(vector), offset = 16 * line;
    auto *owner = reinterpret_cast<OSObject *>(nub);
    if (kpi_IOService_registerInterrupt(nub, static_cast<int>(vector), owner, handler, argument))
        return false;
    if (kpi_IOService_enableInterrupt(nub, static_cast<int>(vector))) {
        kpi_IOService_unregisterInterrupt(nub, static_cast<int>(vector));
        return false;
    }
    // Same EL2 relay registration as other BCM2712 GIC sources.
    register uint64_t call __asm__("x0") = 0x77770008;
    register uint64_t id __asm__("x1") = 160 + vector;
    register uint64_t on __asm__("x2") = 1;
    __asm__ volatile("hvc #0" : "+r"(call) : "r"(id), "r"(on) : "memory");
    if (call) {
        kpi_IOService_disableInterrupt(nub, static_cast<int>(vector));
        kpi_IOService_unregisterInterrupt(nub, static_cast<int>(vector));
        return false;
    }
    mip.wr32(0x60, mip.rd32(0x60) | bit(vector));
    mip.wr32(0x20, mip.rd32(0x20) | bit(vector));
    mip.wr32(0x40, mip.rd32(0x40) & ~bit(vector));
    table.wr32(offset, 0xfffff000);
    table.wr32(offset + 4, 0xff);
    table.wr32(offset + 8, vector);
    table.wr32(offset + 12, 0);
    (void)table.rd32(offset + 12);
    enabled |= bit(vector);
    // Sources are level-triggered on RP1. Re-arm only after the handler
    // has removed the condition. The GIC sees one edge per MSI-X message.
    apbs.wr32(0x808 + 4 * line, 9);
    return true;
}
} // namespace ravyn::header
