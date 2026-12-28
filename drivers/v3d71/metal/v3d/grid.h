#pragma once

#include <stdint.h>

// V3D 7.1 render-list coordinates are byte-sized. Search square and
// one-row-taller supertiles in increasing area, height first on ties.
typedef struct {
    uint32_t width, height; // tiles in one supertile
    uint32_t columns, rows; // supertiles in the frame
} MalumGrid;

static inline MalumGrid malum_grid(uint32_t x, uint32_t y, uint32_t budget) {
    for (uint32_t side = 1;; ++side) {
        const uint32_t columns = (x + side - 1) / side;
        if (columns > 255) continue;
        for (uint32_t height = side; height <= side + 1; height++) {
            const uint32_t rows = (y + height - 1) / height;
            if (rows <= 255 && columns * rows <= budget) return (MalumGrid){side, height, columns, rows};
        }
    }
}
