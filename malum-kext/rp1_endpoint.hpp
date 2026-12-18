#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include <stdint.h>

namespace ravyn {
struct IOLock;
}

namespace ravyn::rp1 {

inline constexpr uint32_t kPcieMiscPcieStatus = 0x4068u;
inline constexpr uint32_t kPcieExtCfgIndex = 0x9000u;
inline constexpr uint32_t kPcieExtCfgData = 0x8000u;

// PCI matching (AppleUSBXHCIPCI) and the kext's own startup can run concurrently. Hold
// configuration_lock() around selector changes. Firmware may have left the
// secondary bus unnumbered. Restore both selectors after configuration cycles.
template <class Registers> struct Access {
    Registers &host;
    const uint32_t buses, index;
    explicit Access(Registers &h) : host(h), buses(h.rd32(0x18)), index(h.rd32(kPcieExtCfgIndex)) {
        if (!buses) host.wr32(0x18, 0x10100);
        const auto bus = buses ? (buses >> 8) & 255 : 1;
        host.wr32(kPcieExtCfgIndex, bus << 20);
    }
    ~Access() {
        host.wr32(kPcieExtCfgIndex, index);
        if (!buses) host.wr32(0x18, 0);
    }
    uint32_t read(unsigned off) { return host.rd32(kPcieExtCfgData + off); }
    void write(unsigned off, uint32_t value) { host.wr32(kPcieExtCfgData + off, value); }
    bool ready() { return read(0) == 0x00011de4 && (read(4) & 6) == 6; }
    unsigned msix() {
        if (!ready() || !(read(4) & 0x100000)) return 0;
        unsigned p = read(0x34) & 252u;
        for (unsigned n = 0; p >= 64 && n < 48; ++n) {
            const auto v = read(p);
            if ((v & 255) == 0x11) return p;
            p = (v >> 8) & 252u;
        }
        return 0;
    }
};

struct Endpoint {
    uint64_t base;
    uint32_t id, classRevision, subsystem;
    uint16_t link;
};

/* Serialises RP1 configuration cycles and MSI-X setup (rp1_bus.cpp). */
IOLock *configuration_lock() noexcept;
/* The RP1 endpoint, discovered once under configuration_lock(), which also programs the PCIe2 inbound
 * DMA windows before any RP1 client uses them. Empty if the link is down. */
Endpoint acquire() noexcept;

template <class Registers> Endpoint discover(Registers &host) {
    if ((host.rd32(kPcieMiscPcieStatus) & 0x30) != 0x30) return {};
    const auto buses = host.rd32(0x18);
    const auto secondary = (buses >> 8) & 255;
    if (buses && (!secondary || secondary > ((buses >> 16) & 255))) return {};
    Access device(host);
    if (!device.ready()) return {};

    // WIN0 maps a PCI address range to inclusive CPU megabyte limits.
    // Validate the entire 4 MiB peripheral window before touching any device.
    const auto limits = host.rd32(0x4070);
    const uint64_t first = ((host.rd32(0x4080) & 255) << 12) | ((limits >> 4) & 4095);
    const uint64_t last = ((host.rd32(0x4084) & 255) << 12) | (limits >> 20);
    const uint64_t pci = (uint64_t(host.rd32(0x4010)) << 32) | host.rd32(0x400c);
    const uint32_t reg = device.read(0x14);
    const uint64_t bar = reg & ~15u;
    if ((reg & 7) || !first || last < first + 3 || bar < pci || bar - pci > ((last - first - 3) << 20) ||
        ((bar - pci) & 0x3fffff))
        return {};
    const auto identity = device.read(8);
    if (identity == UINT32_MAX) return {};
    return {(first << 20) + (bar - pci), device.read(0), identity, device.read(0x2c),
            uint16_t(host.rd32(0xbc) >> 16)};
}

} // namespace ravyn::rp1
