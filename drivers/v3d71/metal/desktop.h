#pragma once
#include "layer.h"

// QuartzCore layer policy for the software compositor. The shader names
// and cutoffs describe the current system's draws, not a Metal convention.
typedef enum { MALUM_SKIP_LAYER, MALUM_IMAGE_LAYER, MALUM_FILL_LAYER } MalumLayerAction;

typedef struct {
    MalumBitmap target, source;
    MalumLayer area;
    size_t x, y, samples;
    bool bound, surface, origin, quad;
    const char *shader;
} MalumDesktopLayer;

static inline bool malum_desktop_size(MalumBitmap target) {
    return target.width >= 1024 && target.height >= 700;
}

static inline bool malum_noise_table(MalumDesktopLayer layer) {
    return layer.bound && !layer.surface && layer.source.width == 32 && layer.source.height == 32 &&
           layer.source.format == 80 && (layer.target.width >= 128 || layer.target.height >= 128);
}

static inline bool malum_widget_axis(size_t extent) {
    return extent == 164 || extent == 180 || extent == 344 || extent == 360;
}

static inline bool malum_shader_prefix(const char *shader, const char *prefix) {
    if (!shader) return false;
    while (*prefix && *shader == *prefix) {
        ++shader;
        ++prefix;
    }
    return !*prefix;
}

static inline bool malum_fill_shader(const char *name) {
    return name && (!strcmp(name, "Xhfc") || !strcmp(name, "Xhfcx"));
}

static inline MalumLayerAction malum_desktop_action(MalumDesktopLayer layer) {
    const MalumBitmap src = layer.source, dst = layer.target;
    const bool screen = malum_desktop_size(dst);
    const char *shader = layer.shader;
    if (!layer.bound) {
        const bool full = layer.area.width == dst.width && layer.area.height == dst.height;
        if (screen && full && (!layer.origin || (!layer.x && !layer.y)) && malum_fill_shader(shader))
            return MALUM_FILL_LAYER;
        return MALUM_SKIP_LAYER;
    }
    if (!layer.samples || !src.base || malum_noise_table(layer)) return MALUM_SKIP_LAYER;
    // Refraction, backdrop blur and shadow inputs are not images.
    const char *const auxiliary[] = {"glass_backgrou", "TmuaBpld", "TdkfBvcm"};
    for (unsigned i = 0; i < sizeof auxiliary / sizeof auxiliary[0]; ++i)
        if (malum_shader_prefix(shader, auxiliary[i])) return MALUM_SKIP_LAYER;
    if (!screen) {
        bool smaller = src.width < dst.width || src.height < dst.height;
        return smaller && !layer.origin && !layer.quad ? MALUM_SKIP_LAYER : MALUM_IMAGE_LAYER;
    }
    if (malum_widget_axis(src.width) && malum_widget_axis(src.height) &&
        (!layer.origin || (layer.x <= 12 && layer.y <= 12)))
        return MALUM_SKIP_LAYER;
    return MALUM_IMAGE_LAYER;
}
