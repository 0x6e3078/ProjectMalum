#pragma once
#include "layer.h"

// The non-black sample count drives desktop placement and diagnostics.
// Retain the extra right-edge sample used for icons on large displays.
static inline size_t malum_sample_content(MalumBitmap image, MalumCoverage alpha) {
    if (!malum_bitmap_bounds(&image)) return 0;
    const size_t stepX = image.width < 24 ? 1 : image.width / 24;
    const size_t stepY = image.height < 24 ? 1 : image.height / 24;
    size_t lit = 0;
    for (size_t y = 0; y < image.height; y += stepY) {
        const uint8_t *color = image.base + y * image.pitch;
        const uint8_t *mask = malum_coverage_row(alpha, y, image.width);
        for (size_t x = 0; x < image.width; x += stepX)
            lit += (malum_read_alpha(color, mask, x, image.format) & 0xffffff) != 0;
        if (image.width >= 1024)
            lit += (malum_read_alpha(color, mask, image.width - 64, image.format) & 0xffffff) != 0;
    }
    return lit;
}

// QuartzCore binds its main color attachment to fragment slot 3. Other
// fragment slots compete by area with a bias for IOSurface-backed data.
// The 32x32 BGRA noise table is only excluded from fragment slots.
typedef enum { MALUM_PRIMARY, MALUM_FRAGMENT, MALUM_REFERENCED, MALUM_VERTEX } MalumBindingKind;

typedef struct {
    void *chosen, *empty;
    size_t samples;
    uint64_t score;
    const char *label;
} MalumChoice;

static inline bool malum_layer_candidate(MalumBindingKind kind, size_t width, size_t height, size_t format,
                                         bool surface) {
    if (width < 2 || height < 2) return false;
    bool dither = !surface && width == 32 && height == 32 && format == 80;
    return !dither || (kind != MALUM_PRIMARY && kind != MALUM_FRAGMENT);
}

// Return true when this group can stop looking. A black direct binding
// remains usable only when every other search yields no content.
static inline bool malum_consider(MalumChoice *best, MalumBindingKind kind, void *token, size_t samples,
                                  uint64_t area, bool surface) {
    if (!samples) {
        if (!best->empty) best->empty = token;
        return false;
    }
    static const char *const labels[] = {"ftex3", "ftex", "used", "vtex"};
    const uint64_t score = area + ((uint64_t)surface << 40);
    if (kind == MALUM_FRAGMENT && score <= best->score) return false;
    best->chosen = token;
    best->label = labels[kind];
    best->samples = samples;
    best->score = score;
    return kind != MALUM_FRAGMENT;
}
