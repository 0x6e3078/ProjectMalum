#include "encoder/geometry.h"
#include <assert.h>
#include <stdio.h>

static void lines(bool packed) {
    const uint8_t config[] = {0, 0, 1, 0};
    const MalumGeometry layout = malum_geometry(config, sizeof config, packed);
    const size_t stride = packed ? 12 : 16;
    enum { count = 182 };
    uint8_t storage[1 + count * 16];
    uint8_t *base = storage + 1;
    for (unsigned i = 0; i < count; ++i) {
        float xy[] = {(float)i, (float)(i / 2)};
        memcpy(base + stride*i, xy, sizeof xy);
        if (packed) memcpy(base + stride*i + 8, (uint8_t[]){0,255,0,255}, 4);
        else memcpy(base + stride*i + 8, (_Float16[]){1.5,-0.5,0,1}, 8);
    }
    const size_t n = count * stride;
    float p[4], a[2], b[2], c[4];
    for (unsigned i = 0; i < count; ++i) {
        assert(malum_vertex(layout, base, n, i, p, a, b, c));
        assert(p[0] == i && p[1] == i / 2 && p[2] == 0 && p[3] == 1);
        assert(c[0] == (packed ? 0 : 1.5f) && c[1] == (packed ? 1 : -0.5f));
        assert(c[2] == 0 && c[3] == 1 && !a[0] && !a[1] && !b[0] && !b[1]);
    }
    assert(!malum_vertex(layout, base, n, count, p, a, b, c));
    assert(!malum_vertex(layout, base, n-1, count-1, p, a, b, c));
    assert(!malum_record_at(layout, base, n, SIZE_MAX));
}

int main(void) {
    lines(true);
    lines(false);
    uint8_t cfg[] = {1,0,2,0};
    float p[4], a[2], b[2], c[4];
    uint8_t bytes[48] = {0};
    memcpy(bytes, (float[]){1,2,3}, 12);
    memcpy(bytes + 12, (uint8_t[]){255,0,1,255}, 4);
    MalumGeometry layout = malum_geometry(cfg, sizeof cfg, false);
    assert(malum_vertex(layout, bytes, 16, 0, p, a, b, c));
    assert(p[0] == 1 && p[1] == 2 && p[2] == 0 && p[3] == 1);
    assert(malum_point_size(layout, bytes, 16, 0) == 3 && c[0] == 1 && c[3] == 1);
    assert(malum_point_size(layout, bytes, 15, 0) == 0);
    cfg[2] = 0;
    memcpy(bytes, (float[]){1,2,3,4,5,6,7,8}, 32);
    memcpy(bytes+32, (_Float16[]){-1,0,2,1}, 8);
    assert(malum_vertex(malum_geometry(cfg, 4, false), bytes, 48, 0, p, a, b, c));
    assert(p[2] == 3 && p[3] == 4 && a[0] == 5 && b[1] == 8 && c[0] == -1 && c[2] == 2);
    memcpy(bytes+32, (uint8_t[]){0,255,0,255}, 4);
    assert(malum_vertex(malum_geometry(cfg, 4, true), bytes, 48, 0, p, a, b, c));
    assert(c[0] == 0 && c[1] == 1 && c[2] == 0 && c[3] == 1);
    cfg[2] = 3;
    assert(!malum_geometry(cfg, 4, false).stride);
    assert(!malum_geometry(cfg, 2, false).stride);
    assert(!malum_geometry(NULL, 4, false).stride);
    puts("PASS surface, line and point layouts, colors, point diameter and buffer limits");
}
