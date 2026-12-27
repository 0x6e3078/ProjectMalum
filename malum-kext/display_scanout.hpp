#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9; cursor scaling from PR #14, fbba17a) by Cosmo;
 * used with permission.
 *
 * Pure freestanding scanout compositing, nearest-neighbor DDA scaling, and cursor
 * clipping/scaling helpers (from Pectin drivers/display/scanout.hpp & cursor.hpp).
 */

#include <stdint.h>

#include "display_hdr.hpp"
#include "hvs_plane.hpp"

namespace malum::display::scanout {

struct Rect {
    int32_t x, y, width, height;

    bool fits(uint32_t columns, uint32_t rows) const noexcept {
        return x >= 0 && y >= 0 && width > 0 && height > 0 &&
               static_cast<uint64_t>(x) + static_cast<uint64_t>(width) <= columns &&
               static_cast<uint64_t>(y) + static_cast<uint64_t>(height) <= rows;
    }
};
static_assert(sizeof(Rect) == 16);

struct Image {
    const uint8_t *pixels;
    uint32_t width, height, pitch;
    uint64_t bytes;
};

// The source index for destination pixel i is floor(i * input / output).
// Advance the quotient and carry the fractional part without dividing in the pixel loop.
struct Samples {
    uint32_t index, step, remainder, denominator, fraction;

    Samples(uint32_t input, uint32_t output) noexcept
        : index(0u), step(input / output), remainder(input % output), denominator(output), fraction(0u) {}

    void advance() noexcept {
        index += step;
        fraction += remainder;
        if (fraction >= denominator) {
            fraction -= denominator;
            ++index;
        }
    }
};

constexpr uint32_t channel(uint32_t src, uint32_t dst, uint32_t weight) noexcept {
    const uint32_t product = (dst & 255u) * weight + 128u;
    const uint32_t sum = (src & 255u) + ((product + (product >> 8)) >> 8);
    return sum > 255u ? 255u : sum;
}

// Premultiplied BGRA source over an opaque display. Preserve destination where source is transparent.
constexpr uint32_t over(uint32_t src, uint32_t dst) noexcept {
    const uint32_t weight = 255u - (src >> 24);
    if (weight == 255u) return dst;
    if (!weight) return src;
    return 0xff000000u | channel(src, dst, weight) | (channel(src >> 8, dst >> 8, weight) << 8) |
           (channel(src >> 16, dst >> 16, weight) << 16);
}

inline void opaque_row(uint32_t *dst, const uint32_t *src, unsigned width) noexcept {
    if (((reinterpret_cast<uintptr_t>(dst) | reinterpret_cast<uintptr_t>(src)) & 7u) == 0u) {
        auto *out = reinterpret_cast<uint64_t *>(dst);
        const auto *in = reinterpret_cast<const uint64_t *>(src);
        for (unsigned i = 0u; i < width / 2u; ++i)
            out[i] = in[i] | 0xff000000ff000000ULL;
        if (!(width & 1u)) return;
        src += width - 1u;
        dst += width - 1u;
        width = 1u;
    }
    for (unsigned i = 0u; i < width; ++i)
        dst[i] = src[i] | 0xff000000u;
}

struct Canvas {
    uint8_t *pixels;
    uint32_t width, height, pitch;

    uint8_t *row(uint32_t y) const noexcept { return pixels + static_cast<uint64_t>(y) * pitch; }

    void clear(uint32_t rgba) const noexcept {
        if (!pixels) return;
        const uint32_t bgra = (rgba & 0xff00ff00u) | ((rgba & 255u) << 16) | ((rgba >> 16) & 255u);
        const uint64_t pair = static_cast<uint64_t>(bgra) * 0x100000001ULL;
        for (unsigned y = 0u; y < height; ++y) {
            if (reinterpret_cast<uintptr_t>(row(y)) & 7u) {
                auto *out = reinterpret_cast<volatile uint32_t *>(row(y));
                for (unsigned i = 0u; i < (width & ~1u); ++i)
                    out[i] = bgra;
            } else {
                auto *out = reinterpret_cast<volatile uint64_t *>(row(y));
                for (unsigned i = 0u; i < width / 2u; ++i)
                    out[i] = pair;
            }
        }
    }

    bool draw(Image image, Rect from, Rect to, bool opaque,
              const uint32_t *background = nullptr) const noexcept {
        if (!pixels || !image.pixels || !from.fits(image.width, image.height) || !to.fits(width, height) ||
            static_cast<uint64_t>(image.pitch) * image.height > image.bytes ||
            static_cast<uint64_t>(image.width) * 4u > image.pitch ||
            static_cast<uint64_t>(width) * 4u > pitch ||
            ((reinterpret_cast<uintptr_t>(pixels) | reinterpret_cast<uintptr_t>(image.pixels) | pitch |
              image.pitch) &
             3u))
            return false;

        if (background &&
            (static_cast<uint32_t>(to.width) != width || static_cast<uint32_t>(to.height) != height))
            clear(*background);

        Samples vertical(static_cast<uint32_t>(from.height), static_cast<uint32_t>(to.height));
        const Samples horizontal(static_cast<uint32_t>(from.width), static_cast<uint32_t>(to.width));
        for (int y = 0; y < to.height; ++y, vertical.advance()) {
            const auto offset =
                static_cast<uint64_t>(static_cast<uint32_t>(from.y) + vertical.index) * image.pitch;
            const auto *input = reinterpret_cast<const uint32_t *>(image.pixels + offset) + from.x;
            auto *output = reinterpret_cast<uint32_t *>(row(static_cast<uint32_t>(to.y) + y)) + to.x;
            if (opaque && from.width == to.width) {
                opaque_row(output, input, static_cast<unsigned>(to.width));
                continue;
            }
            Samples column = horizontal;
            for (int x = 0; x < to.width; ++x, column.advance()) {
                const uint32_t pixel = input[column.index];
                if (opaque || (pixel >> 24) == 255u)
                    output[x] = pixel | 0xff000000u;
                else if (pixel >> 24)
                    output[x] = over(pixel, output[x]);
            }
        }
        return true;
    }
};

// Does a primary plane address word scan `buffer`? The low 30 bits are compared, as for the boot lists.
constexpr bool plane_scans(uint32_t plane_address, uint64_t buffer) noexcept {
    return buffer != 0u && (plane_address & 0x3fffffffu) == static_cast<uint32_t>(buffer & 0x3fffffffu);
}

// Scanout flips: buffer 0 is the output's framebuffer, buffers 1..3 the driver's scanout
// buffers. Every flip rewrites the primary plane's address word, so after a flip to buffer 1
// that word holds buffer 1's address, not buffer 0's. The plane is consistent when its
// address is the buffer in front.
constexpr bool plane_on_front(uint32_t plane_address, uint32_t front, uint64_t buffer0,
                              uint64_t buffer1) noexcept {
    return plane_scans(plane_address, front ? buffer1 : buffer0);
}

} // namespace malum::display::scanout

namespace malum::display::cursor {

// 26B131 submits a BGRA cursor surface independently of the size of its
// destination in output pixels. The HVS scales the original bitmap.
constexpr unsigned layer = 1u;
constexpr uint32_t mask = 1u << layer;
constexpr unsigned source_side = 128u;
constexpr unsigned source_bytes = source_side * source_side * sizeof(uint32_t);
constexpr unsigned max_scale = 4u;
constexpr unsigned output_side = source_side * max_scale;
constexpr unsigned bank_bytes = source_bytes;
constexpr unsigned banks = 3u;

// Pack the visible rows at the same alignment as the desktop scanout.
constexpr unsigned row_bytes(unsigned width) noexcept {
    return (width * sizeof(uint32_t) + 63u) & ~63u;
}
static_assert(row_bytes(source_side) * source_side <= bank_bytes);
static_assert(hvs::desktop_lines + source_side * 4 * 4 / 128 <= hvs::port_lines);

/* QuartzCore stores the pointer with straight alpha. The HVS gets premultiplied pixels, so that half
 * transparent edges are not too bright and scaling does not mix in the colour of transparent pixels.
 * From Pectin (github.com/Cosmo/pectin, 243848a1) by Cosmo, MIT. */
constexpr uint32_t premultiply(uint32_t bgra) noexcept {
    const uint32_t alpha = bgra >> 24;
    const auto scale = [=](unsigned shift) {
        return ((((bgra >> shift) & 255u) * alpha + 127u) / 255u) << shift;
    };
    return (alpha << 24) | scale(16) | scale(8) | scale(0);
}

struct Update {
    uint32_t surface;
    scanout::Rect source;
    scanout::Rect destination;

    static Update read(const uint32_t *record) noexcept {
        const auto rect = [record](unsigned offset) {
            const auto *v = record + offset / 4u + layer * 4u;
            return scanout::Rect{static_cast<int32_t>(v[0]), static_cast<int32_t>(v[1]),
                                 static_cast<int32_t>(v[2]), static_cast<int32_t>(v[3])};
        };
        if (record[0x150u / 4u] & mask) return {};
        return {record[0x9cu / 4u + layer], rect(0xacu), rect(0x10cu)};
    }

    bool accepts(const scanout::Image &image, uint32_t format) const noexcept {
        return format == 0x42475241u && image.pixels && !(reinterpret_cast<uintptr_t>(image.pixels) & 3u) &&
               !(image.pitch & 3u) && image.pitch >= static_cast<uint64_t>(image.width) * 4u &&
               source.fits(image.width, image.height) && source.width <= static_cast<int32_t>(source_side) &&
               source.height <= static_cast<int32_t>(source_side) &&
               (static_cast<uint64_t>(source.y) + static_cast<uint64_t>(source.height) - 1u) * image.pitch +
                       (static_cast<uint64_t>(source.x) + static_cast<uint64_t>(source.width)) * 4u <=
                   image.bytes &&
               destination.width > 0 && destination.width <= static_cast<int32_t>(output_side) &&
               destination.height > 0 && destination.height <= static_cast<int32_t>(output_side) &&
               source.width <= 2 * destination.width && source.height <= 2 * destination.height;
    }
};

// The destination is already relative to this output. Position, size and
// image can change independently; only a new image needs an upload.
struct Snapshot {
    uint32_t *pixels{};
    scanout::Rect rect{};
    int32_t width{}, height{};

    enum Change { unchanged, geometry, bitmap };

    Change refresh(const Update &update, const scanout::Image &image) noexcept {
        const auto &source = update.source;
        const auto &destination = update.destination;
        bool changed = width != source.width || height != source.height;
        const bool moved = rect.x != destination.x || rect.y != destination.y ||
                           rect.width != destination.width || rect.height != destination.height;
        width = source.width;
        height = source.height;
        rect = destination;
        auto *dst = pixels;
        for (int y = 0; y < height; ++y) {
            const auto *row = reinterpret_cast<const uint32_t *>(
                                  image.pixels + (static_cast<uint64_t>(source.y) + y) * image.pitch) +
                              source.x;
            for (int x = 0; x < width; ++x) {
                const uint32_t pixel = row[x];
                if (dst[x] != pixel) {
                    dst[x] = pixel;
                    changed = true;
                }
            }
            dst += source_side;
        }
        return changed ? bitmap : moved ? geometry : unchanged;
    }

    // `white`: nits of the desktop's white on an HDR output, 0 on an SDR one.
    void upload(volatile uint32_t *dst, uint32_t white = 0u) const noexcept {
        const unsigned stride = row_bytes(static_cast<unsigned>(width)) / sizeof(uint32_t);
        for (int y = 0; y < height; ++y, dst += stride)
            for (int x = 0; x < width; ++x) {
                const uint32_t pixel = pixels[y * source_side + x];
                dst[x] = premultiply(white ? hdr::pointer(pixel, white) : pixel);
            }
    }
};

struct Span {
    unsigned offset;
    hvs::Axis axis;
};

// Advance by exactly the output pixels clipped off the leading edge. Split
// the source coordinate between the DMA address and a signed 1/64 phase.
// Never recompute the scale from rounded, clipped source dimensions.
constexpr Span span(unsigned input, unsigned output, unsigned skip, unsigned visible) noexcept {
    using hvs::Filter;
    if (input == output) return {skip, {visible, visible, Filter::Identity, 0, 0}};
    // The advertised 1/2 minimum is the only scale outside the 17-bit
    // polyphase range. Every surviving output then covers two whole pixels.
    if (input == 2 * output) return {2 * skip, {2 * visible, visible, Filter::Trapezoid, 2u << 16, 0}};

    const unsigned step = ((input << 16) / output) & ~1u;
    const unsigned error = (input << 16) - step * output;
    // Quantize the initial phase once, then advance from that same origin.
    const int origin = static_cast<int>((step + error) >> 11) - 32;
    const int center = origin + static_cast<int>((skip * step) >> 10);
    const unsigned first = center > 0 ? static_cast<unsigned>(center) >> 6 : 0;
    const unsigned phase = static_cast<unsigned>(center - static_cast<int>(first * 64)) & 127u;
    return {first, {input - first, visible, Filter::Polyphase, step, phase}};
}

struct Plane : hvs::Plane {
    Plane(const Snapshot &image, uint32_t width, uint32_t height, uint64_t address, uint32_t control,
          unsigned port, unsigned filter_address) noexcept {
        const auto rect = image.rect;
        const int64_t x = rect.x, y = rect.y;
        const int64_t left = x < 0 ? 0 : x, top = y < 0 ? 0 : y;
        const int64_t right = x + rect.width > width ? width : x + rect.width;
        const int64_t bottom = y + rect.height > height ? height : y + rect.height;
        if (left >= right || top >= bottom) return;

        const auto across = span(static_cast<unsigned>(image.width), static_cast<unsigned>(rect.width),
                                 static_cast<unsigned>(left - x), static_cast<unsigned>(right - left));
        const auto down = span(static_cast<unsigned>(image.height), static_cast<unsigned>(rect.height),
                               static_cast<unsigned>(top - y), static_cast<unsigned>(bottom - top));
        const unsigned pitch = row_bytes(static_cast<unsigned>(image.width));
        address += static_cast<uint64_t>(down.offset) * pitch + across.offset * 4u;
        // The two desktop prefetch windows precede the two cursor windows.
        const uint32_t ptr0 = ((512u + port * 256u) << 16) | ((15u - port) << 10) |
                              static_cast<uint32_t>((address >> 32) & 255u);
        compose((control & ~((3u << 18) | 31u)) | 7u, static_cast<uint32_t>(top << 16 | left), 0x2000fff0u,
                across.axis, down.axis, ptr0, static_cast<uint32_t>(address), pitch,
                port * hvs::port_lines + hvs::desktop_lines, filter_address);
    }
};

// A desktop-only flip may reuse the image from an earlier display list.
// Keep track of which image the live and pending lists still reference.
struct Storage {
    unsigned images[banks]{};
    unsigned current{};

    unsigned available(unsigned live, unsigned pending) const noexcept {
        unsigned next = 0u;
        while ((live < banks && images[live] == next) || (pending < banks && images[pending] == next))
            ++next;
        return next;
    }
};

} // namespace malum::display::cursor
