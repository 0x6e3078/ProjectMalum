#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

// The generic QuartzCore vertex function pulls records from slot 1.
// Configuration byte 2 selects the layout. Vertex constant fc_base_color
// (index 1) selects normalized bytes instead of half precision.
typedef enum { MALUM_SURFACE_VERTEX, MALUM_LINE_VERTEX, MALUM_POINT_VERTEX } MalumVertexKind;
typedef struct {
    MalumVertexKind kind;
    unsigned stride, colorOffset;
    bool packed;
} MalumGeometry;

static inline MalumGeometry malum_geometry(const uint8_t *config, size_t length, bool packed) {
    if (!config || length < 3) return (MalumGeometry){0};
    switch (config[2]) {
    case MALUM_SURFACE_VERTEX:
        return (MalumGeometry){MALUM_SURFACE_VERTEX, 48, 32, packed};
    case MALUM_LINE_VERTEX:
        return (MalumGeometry){MALUM_LINE_VERTEX, packed ? 12u : 16u, 8, packed};
    case MALUM_POINT_VERTEX:
        return (MalumGeometry){MALUM_POINT_VERTEX, 16, 12, true};
    default:
        return (MalumGeometry){0};
    }
}

static inline const uint8_t *malum_record_at(MalumGeometry layout, const uint8_t *base, size_t bytes,
                                             size_t index) {
    if (!base || !layout.stride || index >= bytes / layout.stride) return NULL;
    return base + index * layout.stride;
}

static inline bool malum_vertex(MalumGeometry layout, const uint8_t *base, size_t bytes, size_t index,
                                float pos[4], float uv0[2], float uv1[2], float color[4]) {
    const uint8_t *v = malum_record_at(layout, base, bytes, index);
    if (!v) return false;
    if (layout.kind == MALUM_SURFACE_VERTEX) {
        memcpy(pos, v, 16);
        memcpy(uv0, v + 16, 8);
        memcpy(uv1, v + 24, 8);
    } else {
        memcpy(pos, v, 8);
        pos[2] = 0;
        pos[3] = 1;
        uv0[0] = uv0[1] = uv1[0] = uv1[1] = 0;
    }
    const uint8_t *c = v + layout.colorOffset;
    if (layout.packed) {
        for (int i = 0; i < 4; ++i)
            color[i] = c[i] * (1.0f / 255.0f);
    } else {
        _Float16 channels[4];
        memcpy(channels, c, sizeof(channels));
        for (int i = 0; i < 4; ++i)
            color[i] = channels[i];
    }
    return true;
}

static inline float malum_point_size(MalumGeometry layout, const uint8_t *base, size_t bytes, size_t index) {
    const uint8_t *v = malum_record_at(layout, base, bytes, index);
    float size = 0;
    if (v && layout.kind == MALUM_POINT_VERTEX) memcpy(&size, v + 8, sizeof(size));
    return size;
}
