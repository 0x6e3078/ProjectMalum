#pragma once
#include "pixels.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// A view's origin is relative to the allocation, including its selected
// mip and first slice. Its logical bounds exclude all row padding.
typedef struct {
    size_t capacity, offset, pitch, pixelBytes;
    size_t width, height, planes;
} MalumLevel;

typedef struct {
    size_t x, y, z, width, height, depth;
} MalumBox;

typedef struct {
    size_t row, plane;
} MalumStrides;

typedef struct {
    MalumStrides texture, host;
    size_t offset, bytes, rows, planes;
} MalumTransfer;

// A partial block is valid only at the end of the mip. Validate texel
// bounds before rounding the copy up to full blocks.
static inline int malum_block_range(size_t origin, size_t extent, size_t limit, size_t side) {
    return origin < limit && extent && extent <= limit - origin && origin % side == 0 &&
           (extent % side == 0 || extent == limit - origin);
}

static inline int malum_block_region(MalumLevel *l, MalumBox *b, size_t side) {
    if (!malum_block_range(b->x, b->width, l->width, side) ||
        !malum_block_range(b->y, b->height, l->height, side))
        return 0;
    l->width = malum_blocks(l->width, side);
    l->height = malum_blocks(l->height, side);
    b->x /= side;
    b->y /= side;
    b->width = malum_blocks(b->width, side);
    b->height = malum_blocks(b->height, side);
    return 1;
}

static inline int malum_advance(size_t *offset, size_t count, size_t step) {
    size_t span;
    return !__builtin_mul_overflow(count, step, &span) && !__builtin_add_overflow(*offset, span, offset);
}

// Both address ranges must be representable before touching either buffer.
// The Metal selectors give no length for the caller's memory.
static inline int malum_transfer_plan(MalumLevel l, MalumBox b, MalumStrides host, MalumTransfer *out) {
    if (!l.pixelBytes || !b.width || !b.height || !b.depth || b.x >= l.width || b.width > l.width - b.x ||
        b.y >= l.height || b.height > l.height - b.y || b.z >= l.planes || b.depth > l.planes - b.z ||
        l.width > l.pitch / l.pixelBytes)
        return 0;

    const size_t bytes = b.width * l.pixelBytes;
    if (!host.row) host.row = bytes;
    if (host.row < bytes) return 0;
    size_t span = bytes;
    if (!malum_advance(&span, b.height - 1, host.row)) return 0;
    if (b.depth > 1) {
        if (!host.plane && __builtin_mul_overflow(host.row, b.height, &host.plane)) return 0;
        if (host.plane < span || !malum_advance(&span, b.depth - 1, host.plane)) return 0;
    }
    if (span > PTRDIFF_MAX) return 0;

    MalumStrides texture = {l.pitch, 0};
    size_t start = l.offset;
    if (__builtin_mul_overflow(l.pitch, l.height, &texture.plane) ||
        !malum_advance(&start, b.z, texture.plane) || !malum_advance(&start, b.y, l.pitch) ||
        !malum_advance(&start, b.x, l.pixelBytes))
        return 0;
    size_t end = start;
    if (!malum_advance(&end, b.depth - 1, texture.plane) || !malum_advance(&end, b.height - 1, l.pitch) ||
        end > l.capacity || bytes > l.capacity - end)
        return 0;

    *out = (MalumTransfer){texture, host, start, bytes, b.height, b.depth};
    return 1;
}

// One side of a raster-to-raster TFU copy of 32-bit pixels. offset is where
// the image starts in the BO at GPU address va. A texture view, or a plane of
// an IOSurface, starts partway into the root's BO.
typedef struct {
    uint32_t va;
    size_t offset, pitch;
} MalumTfuImage;

// The TFU's input/output addresses and strides in pixels. Returns 0 when the
// TFU cannot do the copy: the caller copies another way.
typedef struct {
    uint32_t iia, iis, ioa, ios, ioc;
} MalumTfuCopy;

static inline int malum_tfu_side(MalumTfuImage s, size_t width, size_t height, uint32_t *address) {
    size_t end = s.offset;
    if (!s.va || s.pitch % 4 || s.pitch / 4 > 0xffff || s.pitch < width * 4 ||
        !malum_advance(&end, height - 1, s.pitch) || !malum_advance(&end, width, 4) ||
        end > (size_t)UINT32_MAX + 1 - s.va)
        return 0;
    // Keep the alignment of the whole-BO copies this path always made.
    *address = s.va + (uint32_t)s.offset;
    return (*address & 63u) == 0;
}

static inline int malum_tfu_copy_plan(MalumTfuImage src, MalumTfuImage dst, size_t width, size_t height,
                                      MalumTfuCopy *out) {
    uint32_t in, to;
    if (!width || !height || width > 0xffff || height > 0xffff || !malum_tfu_side(src, width, height, &in) ||
        !malum_tfu_side(dst, width, height, &to))
        return 0;
    *out = (MalumTfuCopy){in, (uint32_t)(src.pitch / 4), to, (uint32_t)(height << 16 | width),
                          (uint32_t)(dst.pitch / 4) << 16};
    return 1;
}

static inline void malum_copy_rows(MalumTransfer plan, void *destination, MalumStrides to, const void *source,
                                   MalumStrides from) {
    if (plan.bytes == to.row && plan.bytes == from.row) {
        plan.bytes *= plan.rows;
        plan.rows = 1;
    }
    for (size_t z = 0; z < plan.planes; ++z) {
        uint8_t *dst = (uint8_t *)destination + z * to.plane;
        const uint8_t *src = (const uint8_t *)source + z * from.plane;
        for (size_t y = 0; y < plan.rows; ++y)
            memcpy(dst + y * to.row, src + y * from.row, plan.bytes);
    }
}
