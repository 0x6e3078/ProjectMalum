#pragma once
/* Underscan for TVs that overscan the HDMI picture (docs/OVERSCAN.md).
 *
 * The desktop plane is scaled into a smaller rectangle of the unchanged HDMI timing; the HVS
 * fills the rest with the background colour. Pure arithmetic, shared with the host tests. */

#include <stdint.h>

#include "display_scanout.hpp"
#include "display_transfer.hpp"

namespace ravyn::display::underscan {

// 26B131 SLSDisplayGetUnderscanParameters reports 0.75 as the smallest picture scale.
inline constexpr uint32_t kMaxPermille = 250u;

// A boot-arg setting: a uniform shrink of both dimensions, or the output pixels hidden at each edge.
struct Setting {
    uint32_t permille;
    uint32_t left, top, right, bottom;

    constexpr bool none() const noexcept { return !permille && !left && !top && !right && !bottom; }
};

// The part of the output the desktop occupies, in output pixels.
struct Area {
    uint32_t x, y, width, height;

    constexpr bool covers(uint32_t w, uint32_t h) const noexcept {
        return !x && !y && width == w && height == h;
    }
};

// "<percent>[.<tenth>]" (5, 2.5), "<h>,<v>" or "<left>,<top>,<right>,<bottom>" pixels in
// [text, end). Rejects anything else, including a shrink beyond kMaxPermille.
constexpr bool parse(const char *text, const char *end, Setting &out) noexcept {
    out = {};
    if (!text || text == end) return false;
    uint32_t values[4]{};
    unsigned count = 0;
    uint32_t tenth = 0;
    bool decimal = false;
    for (const char *p = text;;) {
        if (p == end || *p < '0' || *p > '9' || count == 4) return false;
        uint32_t v = 0;
        while (p != end && *p >= '0' && *p <= '9') {
            v = v * 10u + static_cast<uint32_t>(*p++ - '0');
            if (v > 4096u) return false;
        }
        values[count++] = v;
        if (p != end && *p == '.' && count == 1) {
            ++p;
            if (p == end || *p < '0' || *p > '9') return false;
            tenth = static_cast<uint32_t>(*p++ - '0');
            decimal = true;
        }
        if (p == end) break;
        if (*p++ != ',' || decimal) return false;
    }
    Setting s{};
    if (count == 1) {
        s.permille = values[0] * 10u + tenth;
        if (s.permille > kMaxPermille) return false;
    } else if (count == 2) {
        s.left = s.right = values[0];
        s.top = s.bottom = values[1];
    } else if (count == 4) {
        s = {0u, values[0], values[1], values[2], values[3]};
    } else {
        return false;
    }
    out = s;
    return true;
}

enum class Arg { Absent, Invalid, Set };

constexpr bool separator(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Looks `name=` up in a raw argument string (PE_boot_args or cmdline.txt): PE_parse_boot_argn
// would hand back "5" as an integer but "2.5" or "16,16" as text, and a one-byte buffer cannot
// tell 5 from '5'. The last occurrence wins; `out` is left alone when there is none.
constexpr Arg from_boot_args(const char *args, const char *name, Setting &out) noexcept {
    Arg found = Arg::Absent;
    while (args && *args) {
        if (separator(*args)) {
            ++args;
            continue;
        }
        const char *p = args;
        while (*args && !separator(*args))
            ++args;
        unsigned i = 0;
        while (name[i] && p != args && *p == name[i]) {
            ++p;
            ++i;
        }
        if (name[i] || p == args || *p != '=') continue;
        Setting s{};
        found = parse(p + 1, args, s) ? Arg::Set : Arg::Invalid;
        out = s;
    }
    return found;
}

// Where the desktop goes on a width x height output: inside the edges the setting leaves
// visible, with the output's aspect ratio, centred. A setting that would leave less than half
// of either dimension (below the HVS minimum scale) is ignored.
constexpr Area visible_area(uint32_t width, uint32_t height, const Setting &s) noexcept {
    const Area full{0u, 0u, width, height};
    if (!width || !height || s.none()) return full;
    uint64_t left = 0, top = 0, w = 0, h = 0;
    if (s.permille) {
        if (s.permille > kMaxPermille) return full;
        w = uint64_t(width) * (1000u - s.permille) / 1000u;
        h = uint64_t(height) * (1000u - s.permille) / 1000u;
        left = (width - w) / 2;
        top = (height - h) / 2;
    } else {
        if (uint64_t(s.left) + s.right >= width || uint64_t(s.top) + s.bottom >= height) return full;
        left = s.left;
        top = s.top;
        w = width - left - s.right;
        h = height - top - s.bottom;
    }
    if (2 * w < width || 2 * h < height) return full;
    uint64_t fit_w = w, fit_h = h;
    if (w * height > h * width)
        fit_w = h * width / height;
    else
        fit_h = w * height / width;
    if (!fit_w || !fit_h) return full;
    return {uint32_t(left + (w - fit_w) / 2), uint32_t(top + (h - fit_h) / 2), uint32_t(fit_w),
            uint32_t(fit_h)};
}

constexpr int64_t floor_div(int64_t a, int64_t b) noexcept {
    const int64_t q = a / b;
    return (a % b && (a < 0) != (b < 0)) ? q - 1 : q;
}

constexpr int32_t clamp32(int64_t v) noexcept {
    return v < INT32_MIN ? INT32_MIN : v > INT32_MAX ? INT32_MAX : static_cast<int32_t>(v);
}

// Where a rectangle given in full-output pixels lands once the output is shown inside `area`.
constexpr scanout::Rect map(const Area &area, uint32_t width, uint32_t height, scanout::Rect r) noexcept {
    if (!width || !height || area.covers(width, height) || r.width <= 0 || r.height <= 0) return r;
    const int64_t x0 = floor_div(int64_t(r.x) * area.width, width);
    const int64_t y0 = floor_div(int64_t(r.y) * area.height, height);
    const int64_t x1 = floor_div((int64_t(r.x) + r.width) * area.width + width - 1, width);
    const int64_t y1 = floor_div((int64_t(r.y) + r.height) * area.height + height - 1, height);
    return {clamp32(area.x + x0), clamp32(area.y + y0), clamp32(x1 - x0 > 0 ? x1 - x0 : 1),
            clamp32(y1 - y0 > 0 ? y1 - y0 : 1)};
}

// QuartzCore may apply the Displays underscan slider by placing layer 0 in a centred, smaller
// destination (it scales the swap on DCP hardware). Only accept that shape, within the 0.75
// range the slider offers; any other destination leaves the desktop on the full output.
inline bool is_underscan_destination(scanout::Rect d, uint32_t width, uint32_t height) noexcept {
    if (!d.fits(width, height)) return false;
    const int64_t w = width, h = height;
    if (d.width == w && d.height == h) return false;
    if (int64_t(d.width) * 1000 < w * (1000 - kMaxPermille) - 1000 ||
        int64_t(d.height) * 1000 < h * (1000 - kMaxPermille) - 1000)
        return false;
    const int64_t dx = 2 * int64_t(d.x) + d.width - w, dy = 2 * int64_t(d.y) + d.height - h;
    return dx >= -2 && dx <= 2 && dy >= -2 && dy <= 2;
}

struct Layout {
    Area outer;   // the boot-arg underscan, applied to every plane
    Area desktop; // the desktop plane
};

// Both rectangles fall back to the full output when the source would need more than the
// HVS's 1/2 minimum scale (e.g. a 2x HiDPI backing store), so the cursor stays on the picture.
inline Layout layout(uint32_t width, uint32_t height, const Setting &s, scanout::Rect destination,
                     Raster source) noexcept {
    const Area full{0u, 0u, width, height};
    const Area outer = visible_area(width, height, s);
    Area desktop = outer;
    if (is_underscan_destination(destination, width, height)) {
        const auto r = map(outer, width, height, destination);
        desktop = {uint32_t(r.x), uint32_t(r.y), uint32_t(r.width), uint32_t(r.height)};
    }
    if (desktop.covers(width, height)) return {full, full};
    const uint64_t src_w = source.width ? source.width : width, src_h = source.width ? source.height : height;
    if (src_w > 2ull * desktop.width || src_h > 2ull * desktop.height) return {full, full};
    // hvs::Desktop treats a source as large as its target as the unmodified firmware plane,
    // whose size and pitch are the full output's. Scale by two pixels instead.
    if (src_w == desktop.width && src_h == desktop.height) {
        desktop.x += 1;
        desktop.width -= 2;
    }
    return {outer, desktop};
}

// The cursor follows the outer transform; it may not shrink below half its bitmap (HVS limit).
constexpr scanout::Rect cursor_rect(const Area &outer, uint32_t width, uint32_t height, scanout::Rect r,
                                    int32_t bitmap_w, int32_t bitmap_h) noexcept {
    if (outer.covers(width, height)) return r;
    auto out = map(outer, width, height, r);
    if (out.width > 0 && out.width * 2 < bitmap_w) out.width = (bitmap_w + 1) / 2;
    if (out.height > 0 && out.height * 2 < bitmap_h) out.height = (bitmap_h + 1) / 2;
    return out;
}

// A plane's first position word holds y in its upper and x in its lower half.
constexpr uint32_t shift_position(uint32_t word, uint32_t x, uint32_t y) noexcept {
    return (((word >> 16) + y) & 0xffffu) << 16 | (((word & 0xffffu) + x) & 0xffffu);
}

// Destination of layer 0 in a 26B131 0x6e0 swap record, which keeps one rectangle per layer.
inline scanout::Rect swap_destination(const uint32_t *record) noexcept {
    const auto *v = record + 0x10cu / 4u;
    return {static_cast<int32_t>(v[0]), static_cast<int32_t>(v[1]), static_cast<int32_t>(v[2]),
            static_cast<int32_t>(v[3])};
}

} // namespace ravyn::display::underscan
