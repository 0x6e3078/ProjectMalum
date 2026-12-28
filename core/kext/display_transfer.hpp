#pragma once
#include <stdint.h>

namespace malum::display {

// Reasons describe the first point where a display copy became impossible.
// Only Done and Fault may have written to the destination.
enum class CopyResult : uint8_t { Done, Fault, InvalidTarget, NoSurface, Unsupported, NoConversion, Mapping };

struct CopyTiming {
    uint64_t hardware_us, buffers_us;
};

// Layout written by the TFU, in pixels and bytes. A native flip needs no
// override to the display's fixed timing and row layout.
struct Raster {
    uint32_t width, height, pitch;

    static constexpr Raster for_copy(uint32_t w, uint32_t h, Raster output, uint32_t capacity) noexcept {
        if (w < 640 || w > 4096 || h < 400 || h > 2160) return {};
        const auto row = w == output.width && h == output.height ? output.pitch : (4 * w + 63) & ~63u;
        if (row < 4 * w || row > 0x1ffff || (row & 3) || uint64_t(row) * h > capacity) return {};
        return {w, h, row};
    }
};

struct RejectionStats {
    uint64_t invalid, missing, unsupported, unconverted, mapping, before_acquire;
    uint64_t present_us, acquire_us, hardware_us, buffers_us, resolve_us;

    RejectionStats snapshot() const noexcept {
        auto read = [](const uint64_t &n) { return __atomic_load_n(&n, __ATOMIC_RELAXED); };
        return {read(invalid),     read(missing),        read(unsupported), read(unconverted),
                read(mapping),     read(before_acquire), read(present_us),  read(acquire_us),
                read(hardware_us), read(buffers_us),     read(resolve_us)};
    }

    // Only failed preparations contribute time. The three copy stages
    // partition the measured call, including the cost of releasing locks.
    void record(CopyResult why, uint64_t present, uint64_t acquire, CopyTiming waits,
                uint64_t total) noexcept {
        auto add = [](uint64_t &n, uint64_t v) { __atomic_fetch_add(&n, v, __ATOMIC_RELAXED); };
        switch (why) {
        case CopyResult::InvalidTarget:
            add(invalid, 1);
            break;
        case CopyResult::NoSurface:
            add(missing, 1);
            break;
        case CopyResult::Unsupported:
            add(unsupported, 1);
            break;
        case CopyResult::NoConversion:
            add(unconverted, 1);
            break;
        case CopyResult::Mapping:
            add(mapping, 1);
            break;
        case CopyResult::Done:
        case CopyResult::Fault:
            return;
        }
        add(present_us, present);
        add(acquire_us, acquire);
        add(hardware_us, waits.hardware_us);
        add(buffers_us, waits.buffers_us);
        if (total >= waits.hardware_us && total - waits.hardware_us >= waits.buffers_us)
            add(resolve_us, total - waits.hardware_us - waits.buffers_us);
    }
};

} // namespace malum::display
