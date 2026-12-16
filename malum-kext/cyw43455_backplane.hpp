#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include <stdint.h>

namespace ravyn::wifi_native {

inline constexpr uint32_t kEnumerationBase = 0x18000000u;
inline constexpr uint32_t kEnumerationLimit = 0x19000000u;
inline constexpr unsigned kEromWordBudget = 1024;

struct CoreRegisters {
    uint32_t registers = 0;
    uint32_t wrapper = 0;
    unsigned revision = 0;
};

struct WlanCores {
    CoreRegisters arm_cr4;
    CoreRegisters sdio;
    CoreRegisters d11[2];
    unsigned d11_count = 0;
};

// AI DMP EROM uses a pair of component descriptors followed by its port and address
// descriptors. Skip address/size extension words before interpreting the next tag.
template <typename Reader> bool read_wlan_cores(Reader read32, uint32_t erom, WlanCores &out) noexcept {
    if ((erom & 3u) || erom < kEnumerationBase || erom > kEnumerationLimit - kEromWordBudget * 4u)
        return false;
    unsigned remaining = kEromWordBudget;
    auto next = [&](uint32_t &word) {
        if (!remaining) return false;
        --remaining;
        const uint32_t address = erom;
        erom += 4;
        return read32(address, word);
    };

    WlanCores found{};
    CoreRegisters *core = nullptr;
    unsigned wrapper_type = 2;
    uint32_t word = 0;
    while (next(word)) {
        if (!(word & 1u)) continue;
        const unsigned tag = word & 0x0fu;
        if (tag == 0x0fu) {
            if (!found.arm_cr4.registers || !found.arm_cr4.wrapper || !found.sdio.registers ||
                !found.sdio.wrapper)
                return false;
            out = found;
            return true;
        }
        if (tag == 1u) {
            const unsigned id = (word >> 8) & 0xfffu;
            if (!next(word) || (word & 0x0fu) != 1u) return false;
            core = id == 0x83eu ? &found.arm_cr4 : id == 0x829u ? &found.sdio : nullptr;
            if (id == 0x812u) { // BCMA WLAN MAC core
                if (found.d11_count == sizeof(found.d11) / sizeof(found.d11[0])) return false;
                core = &found.d11[found.d11_count++];
            }
            wrapper_type = 2; // slave wrapper until a master port descriptor is present
            if (core) {
                if (core->registers || core->wrapper) return false;
                core->revision = word >> 24;
            }
            continue;
        }
        if (tag == 3u) {
            wrapper_type = 3;
            continue;
        }
        if ((tag & 7u) != 5u) continue;

        const unsigned type = (word >> 6) & 3u;
        const unsigned size_type = (word >> 4) & 3u;
        const uint32_t base = word & 0xfffff000u;
        uint32_t upper = 0, size = 0;
        if ((tag & 8u) && !next(upper)) return false;
        if (size_type == 3u) {
            if (!next(size)) return false;
            if ((size & 8u) && !next(size)) return false;
        }
        if (!core || upper || size_type > 1u || base < kEnumerationBase || base >= kEnumerationLimit)
            continue;
        if (type == 0u && !core->registers) core->registers = base;
        if (type == wrapper_type && !core->wrapper) core->wrapper = base;
    }
    return false;
}

} // namespace ravyn::wifi_native
