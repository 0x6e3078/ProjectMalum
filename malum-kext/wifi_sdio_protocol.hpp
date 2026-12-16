#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::wifi_native::sdio {

inline constexpr uint32_t kMaxAddress = 0x1ffffu;
inline constexpr uint32_t kR5ErrorMask = 0xcb00u;

enum class Direction : uint8_t { Read, Write };
enum class AddressMode : uint8_t { Fixed, Increment };
enum class TransferMode : uint8_t { Bytes, Blocks };

constexpr unsigned cmd5_function_count(uint32_t r4) noexcept {
    return (r4 >> 28) & 7u;
}

constexpr uint32_t cmd5_wlan_voltage(uint32_t r4) noexcept {
    // R4 counts functions starting at F1. The WLAN transport needs F1 and F2.
    if ((r4 & (1u << 27)) || cmd5_function_count(r4) < 2u) return 0;
    return r4 & 0x00300000u; // 3.2–3.4 V OCR ranges
}

constexpr bool direct_arg(Direction direction, unsigned function, uint32_t address, uint8_t value,
                          bool read_after_write, uint32_t &out) noexcept {
    if (function > 7 || address > kMaxAddress || (direction == Direction::Read && read_after_write))
        return false;
    out = (direction == Direction::Write ? 1u << 31 : 0u) | (function << 28) |
          (read_after_write ? 1u << 27 : 0u) | (address << 9) | (direction == Direction::Write ? value : 0u);
    return true;
}

constexpr bool extended_arg(Direction direction, unsigned function, uint32_t address,
                            AddressMode address_mode, TransferMode transfer_mode, unsigned count,
                            unsigned block_size, uint32_t &out) noexcept {
    const bool blocks = transfer_mode == TransferMode::Blocks;
    if (function > 7 || address > kMaxAddress || count == 0 || count > 512 ||
        (blocks && (count == 512 || block_size == 0 || block_size > 2048)))
        return false;
    const unsigned bytes = blocks ? count * block_size : count;
    if (address_mode == AddressMode::Increment && bytes - 1u > kMaxAddress - address) return false;
    out = (direction == Direction::Write ? 1u << 31 : 0u) | (function << 28) | (blocks ? 1u << 27 : 0u) |
          (address_mode == AddressMode::Increment ? 1u << 26 : 0u) | (address << 9) | (count & 0x1ffu);
    return true;
}

struct CisInfo {
    uint16_t vendor = 0;
    uint16_t device = 0;
    uint16_t block_size = 0;
    bool has_identity = false;
};

constexpr bool cyw43455_cis_matches(const CisInfo &common, const CisInfo &function1,
                                    const CisInfo &function2) noexcept {
    // An explicit F2 MANFID takes precedence over the common CIS identity.
    const CisInfo &wlan = function2.has_identity ? function2 : common;
    return wlan.has_identity && wlan.vendor == 0x02d0u &&
           (wlan.device == 0x4345u || wlan.device == 0xa9bfu) && function1.block_size >= 64 &&
           function2.block_size >= 512;
}

// Read one CIS byte from F0. Sparse NULL entries and unknown tuples are legal. Bound
// both the address space and the amount of bus work. Publish fields only after END.
template <typename Reader>
bool read_cis(Reader read, uint32_t address, unsigned function, CisInfo &out) noexcept {
    if (!address || address > kMaxAddress || function > 7) return false;
    const uint32_t remaining = kMaxAddress - address + 1u;
    const uint32_t end = address + (remaining < 1024u ? remaining : 1024u);
    CisInfo info{};
    while (address < end) {
        uint8_t code = 0;
        if (!read(address++, code)) return false;
        if (code == 0xffu) {
            out = info;
            return true;
        }
        if (code == 0u) continue;

        uint8_t length = 0;
        if (address == end || !read(address++, length)) return false;
        if (length == 0xffu) {
            out = info;
            return true;
        }
        if (length > end - address) return false;

        uint8_t bytes[4]{};
        if (code == 0x20u) { // CISTPL_MANFID
            if (length < sizeof(bytes)) return false;
            for (unsigned i = 0; i < sizeof(bytes); ++i) {
                if (!read(address + i, bytes[i])) return false;
            }
            const auto vendor = static_cast<uint16_t>(bytes[0] | (bytes[1] << 8));
            const auto device = static_cast<uint16_t>(bytes[2] | (bytes[3] << 8));
            if (info.has_identity && (info.vendor != vendor || info.device != device)) return false;
            info.vendor = vendor;
            info.device = device;
            info.has_identity = true;
        } else if (code == 0x22u) { // CISTPL_FUNCE
            uint8_t type = 0;
            if (length == 0 || !read(address, type)) return false;
            if ((function == 0 && type == 0) || (function != 0 && type == 1)) {
                const unsigned field = function == 0 ? 1u : 12u;
                if (length < (function == 0 ? 4u : 28u) || !read(address + field, bytes[0]) ||
                    !read(address + field + 1u, bytes[1]))
                    return false;
                const auto block_size = static_cast<uint16_t>(bytes[0] | (bytes[1] << 8));
                if (!block_size || (info.block_size && info.block_size != block_size)) return false;
                info.block_size = block_size;
            }
        }
        address += length;
    }
    return false;
}

} // namespace ravyn::wifi_native::sdio
