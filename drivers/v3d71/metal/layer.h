#pragma once
#include "blit.h"

typedef struct {
    const uint8_t *base;
    size_t bytes;
} MalumBytes;

typedef struct {
    MalumBytes slots[16];
    MalumBytes first;
    uint32_t mask;
} MalumArguments;

// Inline arguments shadow buffer bindings only for the first eight slots.
// Bits 16..23 distinguish those inline slots in the frame diagnostic.
static inline void malum_argument(MalumArguments *args, unsigned index, MalumBytes bytes, bool immediate) {
    if (!bytes.base) return;
    if (!args->first.base) args->first = bytes;
    args->slots[index] = bytes;
    args->mask |= 1u << (index + (immediate ? 16 : 0));
}

static inline bool malum_layer_color(MalumBytes bytes, uint32_t *bgra) {
    if (!bytes.base) return false;
    for (unsigned i = 0; i < 4 && bytes.bytes >= (i + 1) * 16; ++i) {
        float v[4];
        memcpy(v, bytes.base + i * 16, sizeof v);
        bool valid = v[3] >= .05f && v[0] + v[1] + v[2] > .02f;
        unsigned full = 0, dark = 0;
        uint8_t channel[4];
        for (unsigned k = 0; valid && k < 4; ++k) {
            if (!(v[k] >= 0 && v[k] <= 1.01f)) {
                valid = false;
                break;
            }
            if (k < 3) {
                full += v[k] > .98f;
                dark += v[k] < .02f;
            }
            channel[k] = (uint8_t)((v[k] > 1 ? 1 : v[k]) * 255);
        }
        // Skip unit vectors, usually rows of a transform.
        if (valid && !(full == 1 && dark == 2)) {
            *bgra = malum_bgra(channel[2], channel[1], channel[0], channel[3]);
            return true;
        }
    }
    return false;
}

typedef struct {
    float low, high;
} MalumRange;

static inline bool malum_layer_range(const float points[4][2], unsigned axis, MalumRange *range) {
    float lo = points[0][axis], hi = lo;
    for (unsigned i = 0; i < 4; ++i) {
        float v = points[i][axis];
        if (!(v >= -16384 && v <= 16384)) return false;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    const float tolerance = (hi - lo) * .02f + .001f;
    unsigned low = 0;
    for (unsigned i = 0; i < 4; ++i) {
        float v = points[i][axis];
        if (v - lo <= tolerance)
            ++low;
        else if (hi - v > tolerance)
            return false;
    }
    *range = (MalumRange){lo, hi};
    return low == 2;
}

static inline bool malum_axis_fits(MalumRange r, size_t limit, bool normalized) {
    if (normalized) return r.low >= -1.05f && r.high <= 1.05f && r.high - r.low >= .01f;
    return r.low >= -2 && r.high <= (float)limit + 2 && r.high - r.low >= 4;
}

static inline bool malum_layer_quad(MalumBytes vertices, size_t width, size_t height, MalumLayer *result) {
    if (!vertices.base || !width || !height || width > 0x7ffffff || height > 0x7ffffff) return false;
    const unsigned strides[] = {16, 8, 24, 32};
    for (unsigned i = 0; i < 4; ++i) {
        if (vertices.bytes < strides[i] * 4) continue;
        float points[4][2];
        for (unsigned v = 0; v < 4; ++v)
            memcpy(points[v], vertices.base + strides[i] * v, sizeof points[v]);
        MalumRange x, y;
        if (!malum_layer_range(points, 0, &x) || !malum_layer_range(points, 1, &y)) continue;
        bool pixels = malum_axis_fits(x, width, false) && malum_axis_fits(y, height, false);
        if (!pixels) {
            // Positive-only unit coordinates also describe UVs.
            if (!(x.low < -.01f || y.low < -.01f) || !malum_axis_fits(x, width, true) ||
                !malum_axis_fits(y, height, true))
                continue;
            x = (MalumRange){(x.low * .5f + .5f) * width, (x.high * .5f + .5f) * width};
            y = (MalumRange){(.5f - y.high * .5f) * height, (.5f - y.low * .5f) * height};
        }
        const int x0 = x.low < 0 ? 0 : (int)x.low;
        const int y0 = y.low < 0 ? 0 : (int)y.low;
        const int x1 = x.high > width ? (int)width : (int)x.high;
        const int y1 = y.high > height ? (int)height : (int)y.high;
        const int minimum = pixels ? 1 : 4;
        if (x1 - x0 < minimum || y1 - y0 < minimum) continue;
        *result = (MalumLayer){x0, y0, x1 - x0, y1 - y0};
        return true;
    }
    return false;
}

typedef struct {
    float x, y;
} MalumPoint;

static inline bool malum_layer_origin(MalumBytes args, MalumPoint *point) {
    float v[4];
    if (!args.base || args.bytes < sizeof v) return false;
    memcpy(v, args.base, sizeof v);
    if (!(v[0] >= -64 && v[0] <= 2048 && v[1] >= -64 && v[1] <= 1200 && v[2] >= -4 && v[2] <= 4 &&
          __builtin_fabsf(v[3] - 1) < .05f))
        return false;
    *point = (MalumPoint){v[0], v[1]};
    return true;
}

// The destination viewport limits placement only when there is no
// geometry. A scissor clips a layer after its position is known.
typedef struct {
    size_t width, height, format;
    size_t x, y;
    bool positioned, offscreen, constrained;
} MalumSource;

static inline MalumLayer malum_place_layer(MalumSource src, size_t width, size_t height, MalumLayer view) {
    if (!src.width || !src.height || (src.width >= width && src.height >= height)) return view;
    MalumLayer out = {view.x, view.y, src.width < width ? src.width : width,
                      src.height < height ? src.height : height};
    const bool full = src.width == width;
    if (full && src.height >= 20 && src.height <= 48 && (!src.positioned || !src.y)) {
        out.x = out.y = 0;
    } else if (src.positioned) {
        out.x = src.x;
        const bool menu = !src.offscreen && src.y <= 14 && out.height <= 32 && out.width <= 200 &&
                          (src.format == 1 || (src.width <= 48 && src.height <= 32));
        // Only menu glyphs arrive in top-down coordinates.
        out.y = menu ? src.y : src.y + out.height <= height ? height - src.y - out.height : 0;
    } else if (full && src.height < height) {
        out.x = out.y = 0;
    } else if (!src.constrained) {
        out.x = (width - out.width) / 2;
        out.y = (height - out.height) / 2;
    }
    return out;
}
