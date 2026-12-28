#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include <stddef.h>
#include <stdint.h>

namespace malum::boot {

inline constexpr uint32_t kRadioStart = 0x42e00000u;
inline constexpr uint32_t kBluetoothHcdPa = 0x42ef0000u;
inline constexpr uint32_t kRadioEnd = 0x42f00000u;
inline constexpr uint32_t kBluetoothHcdMaxBytes = kRadioEnd - kBluetoothHcdPa;
inline constexpr uint32_t kBluetoothHcdBytes = 63806;
inline constexpr uint32_t kBluetoothHcdCrc32 = 0x4e8b3271u;
inline constexpr size_t kBluetoothHcdDescriptorBytes = 24;
static_assert(kBluetoothHcdBytes <= kRadioEnd - kBluetoothHcdPa);

struct BluetoothHcdDescriptor {
    uint32_t pa;
    uint32_t size;
    uint32_t crc32;
};

constexpr uint32_t load_le32(const uint8_t *bytes) noexcept {
    return bytes[0] | (static_cast<uint32_t>(bytes[1]) << 8) | (static_cast<uint32_t>(bytes[2]) << 16) |
           (static_cast<uint32_t>(bytes[3]) << 24);
}

constexpr bool parse_bluetooth_hcd_descriptor(const uint8_t *bytes, size_t length,
                                              BluetoothHcdDescriptor &out) noexcept {
    // <u64 physical address, u64 size, u32 CRC32, u32 reserved>.
    if (!bytes || length != kBluetoothHcdDescriptorBytes) return false;
    const uint32_t pa = load_le32(bytes);
    const uint32_t pa_hi = load_le32(bytes + 4);
    const uint32_t size = load_le32(bytes + 8);
    const uint32_t size_hi = load_le32(bytes + 12);
    const uint32_t crc = load_le32(bytes + 16);
    const uint32_t reserved = load_le32(bytes + 20);
    if (pa != kBluetoothHcdPa || pa_hi != 0u) return false;
    if (size == 0u || size > kBluetoothHcdMaxBytes || size_hi != 0u) return false;
    if (reserved != 0u) return false;
    out = {pa, size, crc};
    return true;
}

constexpr bool valid_bluetooth_hcd_descriptor(const uint8_t *bytes, size_t length) noexcept {
    // <u64 physical address, u64 size, u32 CRC32, u32 reserved>.
    return bytes && length == kBluetoothHcdDescriptorBytes && load_le32(bytes) == kBluetoothHcdPa &&
           !load_le32(bytes + 4) && load_le32(bytes + 8) == kBluetoothHcdBytes && !load_le32(bytes + 12) &&
           load_le32(bytes + 16) == kBluetoothHcdCrc32 && !load_le32(bytes + 20);
}

template <typename WordReader>
void copy_bytes(WordReader read_word, uint32_t offset, uint8_t *dest, uint32_t size) noexcept {
    while (size) {
        uint32_t word = read_word(offset & ~3u) >> ((offset & 3u) * 8u);
        for (unsigned i = offset & 3u; i < 4u && size; ++i, --size, ++offset, word >>= 8) {
            *dest++ = static_cast<uint8_t>(word);
        }
    }
}

// Device mappings require aligned loads. Derive byte order from each little-endian word
// and exclude the Stage-1 padding from the checksum. Works on RAM fixtures in host tests.
template <typename WordReader> uint32_t firmware_crc32(WordReader read_word, uint32_t length) noexcept {
    uint32_t crc = 0xffffffffu;
    for (uint32_t offset = 0; offset < length; offset += 4) {
        uint32_t word = read_word(offset);
        const uint32_t tail = length - offset;
        const uint32_t bytes = tail < 4u ? tail : 4u;
        for (uint32_t i = 0; i < bytes; ++i) {
            crc ^= word & 0xffu;
            word >>= 8;
            for (unsigned bit = 0; bit < 8; ++bit) {
                crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
            }
        }
    }
    return ~crc;
}

} // namespace malum::boot
