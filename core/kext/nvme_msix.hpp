#pragma once
/* One MSI-X vector for the NVMe drive: finding its table entry and switching it on. No kernel dependencies, so
 * it is host-tested (tests/nvme_irq_driver.cpp).
 * Ported from Pectin (github.com/Cosmo/pectin, b4afe8d) by Cosmo; MIT, used with permission.
 *
 * Config has read(offset) and write(offset, value) for the drive's configuration space, Bar has rd32 and wr32 for
 * BAR0. */
#include <stdint.h>

namespace malum::nvme::msix {

inline constexpr uint32_t kEnable = 1u << 31, kFunctionMask = 1u << 30;

struct Place {
    uint32_t cap;   /* the MSI-X capability; 0: none that can be used */
    uint32_t entry; /* table entry 0 in BAR0 */
};

/* The table has to be in BAR0, within the `mapped` bytes the driver has of it. */
template <class Config> Place find(Config &drive, uint32_t mapped) noexcept {
    if (!(drive.read(0x04u) & (1u << 20))) return {};
    uint32_t cap = drive.read(0x34u) & 0xFCu;
    for (unsigned hops = 0u; cap >= 0x40u && hops < 48u; ++hops) {
        const uint32_t header = drive.read(cap);
        if ((header & 0xFFu) == 0x11u) {
            const uint32_t table = drive.read(cap + 4u);
            const uint32_t entry = table & ~7u;
            if ((table & 7u) != 0u || entry > mapped - 16u) return {};
            return {cap, entry};
        }
        cap = (header >> 8) & 0xFCu;
    }
    return {};
}

template <class Config> void disable(Config &drive, const Place &p) noexcept {
    drive.write(p.cap, drive.read(p.cap) & ~kEnable);
}

/* Entry 0 sends `data` to `address`. It is written with MSI-X off, and read back so that it has arrived before
 * MSI-X goes on. */
template <class Config, class Bar>
bool enable(Config &drive, Bar &bar0, const Place &p, uint64_t address, uint32_t data) noexcept {
    disable(drive, p);
    bar0.wr32(p.entry + 0u, static_cast<uint32_t>(address));
    bar0.wr32(p.entry + 4u, static_cast<uint32_t>(address >> 32));
    bar0.wr32(p.entry + 8u, data);
    bar0.wr32(p.entry + 12u, 0u); /* not masked */
    if (bar0.rd32(p.entry) != static_cast<uint32_t>(address) || bar0.rd32(p.entry + 8u) != data) return false;
    drive.write(p.cap, (drive.read(p.cap) | kEnable) & ~kFunctionMask);
    if ((drive.read(p.cap) & (kEnable | kFunctionMask)) == kEnable) return true;
    disable(drive, p);
    return false;
}

} // namespace malum::nvme::msix
