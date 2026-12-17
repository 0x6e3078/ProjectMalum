#include "texture_choice.h"
#include <assert.h>
#include <stdio.h>

static void attributes(void) {
    const float color[] = {1, 0, 0, 1, .5f, .25f, .75f, 1.01f};
    uint8_t bytes[129];
    memcpy(bytes + 1, color, sizeof color);
    uint32_t word = 0;
    MalumBytes values = {bytes + 1, sizeof color};
    assert(malum_layer_color(values, &word) && word == 0xff7f3fbfu);
    values.bytes--;
    assert(!malum_layer_color(values, &word));
    MalumArguments args = {0};
    malum_argument(&args, 2, values, true);
    malum_argument(&args, 14, (MalumBytes){bytes, 15}, false);
    assert(args.first.base == bytes + 1 && args.mask == 0x44000);
    MalumPoint origin;
    assert(malum_layer_origin(args.first, &origin) && origin.x == 1 && origin.y == 0);
    assert(!malum_layer_origin(args.slots[14], &origin));

    MalumLayer quad;
    for (unsigned stride = 8; stride <= 32; stride += 8) {
        memset(bytes, 0, sizeof bytes);
        for (unsigned i = 0; i < 4; ++i) {
            float point[2] = {i % 2 ? 80 : 6, i / 2 ? 40 : 14};
            memcpy(bytes + 1 + i * stride, point, sizeof point);
        }
        assert(malum_layer_quad((MalumBytes){bytes + 1, stride * 4}, 128, 128, &quad));
        assert(quad.x == 6 && quad.y == 14 && quad.width == 74 && quad.height == 26);
    }
    const float ndc[] = {-1, 0, 0, 0, -1, 1, 0, 1};
    assert(malum_layer_quad((MalumBytes){(const uint8_t *)ndc, sizeof ndc}, 640, 480, &quad));
    assert(!quad.x && !quad.y && quad.width == 320 && quad.height == 240);
    const float unit[] = {0, 0, 1, 0, 0, 1, 1, 1};
    assert(!malum_layer_quad((MalumBytes){(const uint8_t *)unit, sizeof unit}, 640, 480, &quad));
}

static void placement(void) {
    MalumLayer view = {4, 5, 800, 600};
    MalumSource src = {.width=128, .height=128, .format=80, .x=82, .y=13, .positioned=true};
    MalumLayer icon = malum_place_layer(src, 1920, 1080, view);
    assert(icon.x == 82 && icon.y == 939 && icon.width == 128 && icon.height == 128);
    src.height = 24;
    src.format = 1;
    MalumLayer menu = malum_place_layer(src, 1920, 1080, view);
    assert(menu.x == 82 && menu.y == 13 && menu.width == 128 && menu.height == 24);
    src.width = src.height = 64;
    src.offscreen = true;
    MalumLayer card = malum_place_layer(src, 448, 256, view);
    assert(card.x == 82 && card.y == 179 && card.width == 64 && card.height == 64);
    src.positioned = false;
    MalumLayer centered = malum_place_layer(src, 448, 256, view);
    assert(centered.x == 192 && centered.y == 96);
    src.constrained = true;
    MalumLayer clipped = malum_place_layer(src, 448, 256, view);
    assert(clipped.x == 4 && clipped.y == 5);
}

static void selection(void) {
    uint8_t bytes[1024] = {0};
    MalumBitmap bitmap = {bytes, sizeof bytes, sizeof bytes, 1024, 1, 1};
    const MalumCoverage none = {0};
    bytes[960] = 100;
    assert(malum_sample_content(bitmap, none) == 1);
    bytes[42] = 255;
    assert(malum_sample_content(bitmap, none) == 2);
    bitmap.width = 1023;
    assert(malum_sample_content(bitmap, none) == 1);
    bitmap.length--;
    assert(!malum_sample_content(bitmap, none));
    for (unsigned kind = 0; kind < 4; ++kind) {
        assert(malum_layer_candidate(kind, 32, 32, 80, false) == (kind >= 2));
        assert(malum_layer_candidate(kind, 32, 32, 80, true));
        assert(malum_layer_candidate(kind, 32, 32, 81, false));
        assert(!malum_layer_candidate(kind, 1, 32, 80, true));
    }
    MalumChoice c = {0};
    int a, b, d;
    assert(!malum_consider(&c, MALUM_PRIMARY, &a, 0, 0, false));
    assert(!malum_consider(&c, MALUM_FRAGMENT, &b, 0, 0, false));
    assert(c.empty == &a && !c.chosen);
    assert(!malum_consider(&c, MALUM_FRAGMENT, &a, 10, 4096, false));
    assert(!malum_consider(&c, MALUM_FRAGMENT, &b, 1, 1024, true));
    assert(!malum_consider(&c, MALUM_FRAGMENT, &d, 9, 1024, true));
    assert(c.chosen == &b && c.samples == 1 && !strcmp(c.label, "ftex"));
    assert(!malum_consider(&c, MALUM_FRAGMENT, &d, 4, 2048, true));
    assert(c.chosen == &d);
    c = (MalumChoice){0};
    assert(malum_consider(&c, MALUM_PRIMARY, &d, 3, 10, false));
    assert(!strcmp(c.label, "ftex3"));
}

int main(void) {
    selection();
    attributes();
    placement();
    puts("PASS compositor bindings, colors, pixel and NDC quads, menu, Dock and notification layers");
}
