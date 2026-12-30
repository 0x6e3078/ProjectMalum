// SPDX-License-Identifier: MIT
#pragma once
#include "rk3588_hdmi_mode.hpp"

namespace malum::rk3588_hdmi {

struct Rect {
    int32_t x, y, width, height;
};

// A retained and mapped linear BGRA IOSurface, valid only for the duration of submit.
struct Layer {
    bool updated = false;
    const uint32_t *pixels = nullptr; // null on disable
    uint32_t stride = 0;
    Rect from{}, to{};

    bool valid(unsigned width, unsigned height, uint64_t bytes, bool pointer) const noexcept {
        if (!pixels || reinterpret_cast<uintptr_t>(pixels) % 4 || !width || !height || width > 4096 ||
            height > 2560 || stride < width || uint64_t(stride) * 4 * height > bytes)
            return false;
        if (from.x < 0 || from.y < 0 || from.width <= 0 || from.height <= 0 ||
            int64_t(from.x) + from.width > width || int64_t(from.y) + from.height > height)
            return false;
        // A pointer larger than its window is cut.
        if (pointer) return to.width > 0 && to.height > 0 && to.width <= 4096 && to.height <= 4096;
        return !to.x && !to.y && to.width == int(kMode.width) && to.height == int(kMode.height) &&
               from.width == to.width && from.height == to.height;
    }
};

// The pixels of the last pointer that was drawn whole, to tell a move from a new image without drawing.
struct PointerSource {
    uint32_t *pixels = nullptr; // kSide * kSide
    Rect from{}, to{};
    bool whole = false;

    bool keep(const Layer &p) noexcept {
        const bool fits = p.pixels && p.to.x >= 0 && p.to.y >= 0 && p.to.x <= int(kMode.width - kSide) &&
                          p.to.y <= int(kMode.height - kSide) &&
                          int64_t(p.from.width) * p.from.height <= int(kSide * kSide);
        bool same = whole && fits && from.width == p.from.width && from.height == p.from.height &&
                    to.width == p.to.width && to.height == p.to.height;
        whole = fits;
        if (!fits) return false;
        from = p.from;
        to = p.to;
        auto *old = pixels;
        for (int32_t y = 0; y < from.height; ++y) {
            const auto *row = p.pixels + (uint64_t(from.y) + y) * p.stride + from.x;
            for (int32_t x = 0; x < from.width; ++x, ++old) {
                same &= *old == row[x];
                *old = row[x];
            }
        }
        return same;
    }
};

struct Frame {
    Layer desktop, pointer;
    uint64_t turn = 0;       // of a desktop that the GPU did not take
    uint32_t background = 0; // BGRA, for a frame without a desktop
};

// The masks at +0x14c and +0x150 of a 26B131 swap. SwapSetLayer uses bits 0 to 3 and sets both bits to
// turn a layer off. SwapSetBackgroundColor sets bit 31 in both and puts 0xffBBGGRR at +0x154.
constexpr uint32_t kBackgroundUpdate = 1u << 31;
constexpr bool supported(uint32_t updates, uint32_t disabled) noexcept {
    return !(updates & ~(kBackgroundUpdate | 0xfu)) && !(updates & ~disabled & 0xcu);
}
constexpr uint32_t background_pixel(uint32_t color) noexcept {
    return 0xff000000u | (color & 0xffu) << 16 | (color & 0xff00u) | (color >> 16 & 0xffu);
}

// SwapSetColorMatrix, selector 69 with 0x88 bytes on 26B131: byte 0 set for no matrix, from +8 three
// offsets, the 3x3 matrix and three more offsets in 32.32 fixed point. WindowServer sends one per frame.
constexpr uint32_t kColorMatrixBytes = 0x88;
constexpr bool leaves_colors_alone(const uint64_t (&in)[kColorMatrixBytes / 8]) noexcept {
    if (in[0] & 0xff) return true;
    for (unsigned i = 0; i < 15; ++i)
        if (in[1 + i] != (i == 3 || i == 7 || i == 11 ? 1ULL << 32 : 0)) return false;
    return true;
}

// Keep the full window on screen and shift its image
// inside the window at an edge. Input is straight alpha, MIX0 consumes premultiplied BGRA.
// `changed` is set if any pixel of `out` is new: a pointer that only moves keeps its image.
inline uint32_t draw_pointer(uint32_t *out, const Layer &p, bool &changed) noexcept {
    const auto put = [&](uint32_t pixel) {
        changed |= *out != pixel;
        *out++ = pixel;
    };
    const auto clamp = [](int32_t v, int32_t limit) { return v < 0 ? 0 : v > limit ? limit : v; };
    const int32_t left = clamp(p.to.x, kMode.width - kSide), top = clamp(p.to.y, kMode.height - kSide);
    for (int32_t y = 0; y < int(kSide); ++y) {
        const int64_t dy = int64_t(top) + y - p.to.y;
        for (int32_t x = 0; x < int(kSide); ++x) {
            const int64_t dx = int64_t(left) + x - p.to.x;
            if (!p.pixels || dx < 0 || dy < 0 || dx >= p.to.width || dy >= p.to.height) {
                put(0);
                continue;
            }
            const auto u = p.from.x + dx * p.from.width / p.to.width;
            const auto v = p.from.y + dy * p.from.height / p.to.height;
            const auto pixel = p.pixels[v * p.stride + u];
            const unsigned a = pixel >> 24;
            const auto channel = [=](unsigned shift) {
                return ((((pixel >> shift) & 255) * a + 127) / 255) << shift;
            };
            put((a << 24) | channel(16) | channel(8) | channel(0));
        }
    }
    return (uint32_t(top) << 16) | left;
}
} // namespace malum::rk3588_hdmi
