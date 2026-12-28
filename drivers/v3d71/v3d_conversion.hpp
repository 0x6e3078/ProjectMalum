#pragma once
#include <stdint.h>

namespace malum::v3d {

constexpr uint32_t kScanoutBgra = 0x42475241u;     // BGRA
constexpr uint32_t kScanoutRgbaHalf = 0x52476841u; // RGhA

constexpr bool needs_conversion(uint32_t format) noexcept {
    return format == kScanoutRgbaHalf;
}

// Lookup and use are both protected by the BO table lock. Surface IDs can
// be recycled. Only the retained object and its creating client identify
// an eligible conversion. Preserve slot order if several versions exist.
template <class Buffer, class Surface>
Buffer *find_conversion(Buffer *table, uint32_t end, Surface *surface, uintptr_t owner, uint32_t width,
                        uint32_t height) noexcept {
    for (uint32_t i = 0; i < end; ++i) {
        auto &entry = table[i];
        if (!entry.used || entry.scanout_source != surface || entry.owner != owner) continue;
        const uint64_t stride = entry.scanout_pitch;
        if (stride >= uint64_t(width) * 4 && stride * height <= entry.size_bytes) return &entry;
    }
    return nullptr;
}

} // namespace malum::v3d
