// SPDX-License-Identifier: MIT
#pragma once
/* A PCI Express device's own capability, and whether an SMMUv3 lets its DMA through. Without I/O, so that
 * tests/pci_altra_driver.cpp can run it. PCI Express Base Specification, 7.5.3; Arm IHI 0070, 6.3. */

#include <stdint.h>

namespace malum::pci_altra {

inline constexpr uint32_t kCommand = 0x04u, kMemory = 1u << 1, kBusMaster = 1u << 2;
inline constexpr uint32_t kDeviceControl = 0x08u, kNoSnoop = 1u << 11; /* from the capability's start */
inline constexpr uint32_t kRelaxedOrdering = 1u << 4;
inline constexpr uint32_t kLinkControlStatus = 0x10u;
inline constexpr uint32_t kSmmuCr0 = 0x20u, kSmmuGbpa = 0x44u;

/* Where the PCI Express capability starts, or 0. `read` gets the 32 bits at an offset. */
template <class Read> constexpr uint32_t express_capability(Read read) noexcept {
    if (read(0u) == 0xFFFFFFFFu || (read(kCommand) & (1u << 20)) == 0u) return 0u;
    uint32_t at = read(0x34u) & 0xFCu;
    for (uint32_t n = 0u; n < 48u && at >= 0x40u; ++n) { /* there is room for no more */
        const uint32_t head = read(at);
        if ((head & 0xFFu) == 0x10u) return at;
        at = head >> 8 & 0xFCu;
    }
    return 0u;
}

/* The status half of these two registers is cleared by writing ones, so it is written as zeros. */
constexpr uint32_t command_value(uint32_t now, bool on) noexcept {
    return on ? (now & 0xFFFFu) | kMemory | kBusMaster : now & 0xFFFFu & ~kBusMaster;
}
constexpr uint32_t without_no_snoop(uint32_t now) noexcept {
    return now & 0xFFFFu & ~kNoSnoop;
}

/* Firmware leaves the SMMU off. Then GBPA says what happens to DMA: bit 20 set means that it is aborted. */
constexpr bool smmu_passes(uint32_t cr0, uint32_t gbpa) noexcept {
    return cr0 != 0xFFFFFFFFu && (cr0 & 1u) == 0u && (gbpa & (1u << 20)) == 0u;
}

/* The serial number of an NVMe drive, up to 20 characters and a zero (NVMe Base Specification, Identify Controller). An empty one
 * is the same as none. */
inline constexpr uint32_t kSerialBytes = 21u;
constexpr bool same_serial(const char (&named)[kSerialBytes], const char *drive) noexcept {
    if (named[0] == '\0') return false;
    for (uint32_t i = 0u; i < kSerialBytes; ++i) {
        if (named[i] != drive[i]) return false;
        if (named[i] == '\0') return true;
    }
    return false;
}

} // namespace malum::pci_altra
