#pragma once

#include "display_transfer.hpp"

namespace ravyn::display::hvs {

// BCM2712 HVS6 linear RGB planes. The hardware walks a variable-length
// instruction stream. A scaled plane has a second size before its pointers.
constexpr uint32_t unity = 1u << 15;
constexpr uint32_t end = 1u << 31;
constexpr uint32_t context = 0xc0c0c0c0u;
constexpr unsigned pointer_word(uint32_t control) noexcept {
    return control & unity ? 5 : 6;
}
constexpr uint32_t chain(uint32_t control, unsigned words) noexcept {
    return (control & ~(63u << 24)) | (words << 24);
}

// Eight subpixel phases of a linear filter, sampled at phase centers.
// Four 9-bit taps per phase, normalized to 256. The second half mirrors
// the first in word order with a padding tap at the axis of symmetry.
constexpr unsigned filter_words = 11;
constexpr uint32_t coefficient_word(unsigned i) noexcept {
    if (i == 5) return 240u | (240u << 9);
    const unsigned start = 3 * (i < 5 ? i : 10 - i);
    uint32_t value = 0;
    for (unsigned j = 0; j < 3; ++j) {
        const unsigned tap = start + j;
        if (tap >= 8) value |= (16 + 32 * (tap - 8)) << (9 * j);
    }
    return value;
}

enum class Filter { Identity, Polyphase, Trapezoid };

struct Axis {
    uint32_t input, output;
    constexpr Filter filter() const noexcept {
        if (input == output) return Filter::Identity;
        return 2 * input <= 3 * output ? Filter::Polyphase : Filter::Trapezoid;
    }
    constexpr uint32_t step() const noexcept { return (input << 16) / output; }
    constexpr uint32_t polyphase() const noexcept {
        // Start half a pixel before the first center. Split quantization
        // error across both ends, in units of 1/64 source pixel.
        const uint32_t increment = step() & ~1u;
        const uint32_t correction = ((input << 16) - increment * output) >> 11;
        return (1u << 30) | (increment << 8) | ((correction - 32u) & 127u);
    }
};

// Rows are horizontal, columns vertical, in Filter order. 1:1 bypasses
// both scaler fields via UNITY.
constexpr uint32_t mode(Filter horizontal, Filter vertical) noexcept {
    constexpr uint8_t fields[3][3] = {{0, 5, 6}, {4, 0, 2}, {7, 1, 3}};
    return fields[unsigned(horizontal)][unsigned(vertical)];
}

struct Desktop {
    // At most ten fixed words, one line buffer, four mixed-axis
    // parameters and four filter pointers. Includes the plane terminator.
    static constexpr unsigned limit = 19;
    uint32_t words[limit];
    unsigned size;

    Desktop(const uint32_t (&base)[8], Raster source, uint32_t width, uint32_t height, unsigned port,
            uint32_t filter_address) noexcept
        : size(0) {
        if (!source.width || (source.width == width && source.height == height)) {
            for (unsigned i = 0; i < 8; ++i)
                words[size++] = base[i];
            words[4] = context;
        } else {
            const auto across = source.width * height;
            const auto down = source.height * width;
            const Axis x{source.width, across < down ? (across + source.height / 2) / source.height : width};
            const Axis y{source.height, down < across ? (down + source.width / 2) / source.width : height};
            const Filter h = x.filter(), v = y.filter();
            const bool scaled = h != Filter::Identity || v != Filter::Identity;
            const auto field = mode(h, v);
            words[size++] =
                (base[0] & ~(unity | (63u << 5))) | (scaled ? (field << 5) | (field << 8) : unity);
            words[size++] = ((height - y.output) / 2 << 16) | ((width - x.output) / 2);
            words[size++] = base[2];
            if (scaled) words[size++] = ((y.output - 1) << 16) | (x.output - 1);
            words[size++] = ((y.input - 1) << 16) | (x.input - 1);
            words[size++] = context;
            words[size++] = base[5];
            words[size++] = base[6];
            words[size++] = (base[7] & ~0x1ffffu) | source.pitch;
            // Each port owns half the line buffer. Even at 4096 pixels,
            // four RGB(A) components and four taps use only 512 units.
            if (v != Filter::Identity) words[size++] = port * 512u;
            if (h == Filter::Polyphase) words[size++] = x.polyphase();
            if (v == Filter::Polyphase) {
                words[size++] = y.polyphase();
                words[size++] = context;
            }
            if (h == Filter::Trapezoid) trapezoid(x);
            if (v == Filter::Trapezoid) {
                trapezoid(y);
                words[size++] = context;
            }
            if (h == Filter::Polyphase || v == Filter::Polyphase)
                for (unsigned i = 0; i < 4; ++i)
                    words[size++] = filter_address;
        }
        words[size++] = end;
        words[0] = chain(words[0], size);
    }

  private:
    void trapezoid(Axis axis) noexcept {
        const auto increment = axis.step();
        words[size++] = increment << 8;
        words[size++] = UINT32_MAX / increment;
    }
};

} // namespace ravyn::display::hvs
