#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "radio_boot_data.hpp"

namespace malum::wifi_native {

inline constexpr uint64_t kFirmwarePa = boot::kRadioStart;
inline constexpr uint32_t kFirmwareCapacity = boot::kBluetoothHcdPa - boot::kRadioStart;
inline constexpr size_t kFirmwareDescriptorSize = 32;

using boot::firmware_crc32;
using boot::load_le32;

struct FirmwareDescriptor {
    uint32_t bytes;
    uint32_t binary_bytes;
    uint32_t nvram_bytes;
    uint32_t clm_bytes;
    uint32_t crc32;
};

constexpr bool decode_firmware_descriptor(const uint8_t *data, size_t size,
                                          FirmwareDescriptor &out) noexcept {
    if (!data || size != kFirmwareDescriptorSize || load_le32(data) != kFirmwarePa ||
        load_le32(data + 4) != 0 || load_le32(data + 12) != 0)
        return false;
    const FirmwareDescriptor parsed{load_le32(data + 8), load_le32(data + 16), load_le32(data + 20),
                                    load_le32(data + 24), load_le32(data + 28)};
    const uint64_t sum = static_cast<uint64_t>(parsed.binary_bytes) + parsed.nvram_bytes + parsed.clm_bytes;
    if (!parsed.binary_bytes || !parsed.nvram_bytes || !parsed.clm_bytes || sum != parsed.bytes ||
        parsed.bytes > kFirmwareCapacity)
        return false;
    out = parsed;
    return true;
}

} // namespace malum::wifi_native
