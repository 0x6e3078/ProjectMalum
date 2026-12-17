#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "raster.h"

static void triangles(void) {
    MalumLighting light = {.mvp = {[0]=1,[5]=1,[10]=1,[15]=1}, .lightDir = {0,0,1,1}};
    MalumVertex v[] = {
        {.x=-1, .y= 1, .r=1, .a=.5f},
        {.x=-1, .y=-1, .r=1},
        {.x= 1, .y= 1, .r=1}
    };
    uint32_t color[8][11] = {0};
    float depth[64];
    for (int i = 0; i < 64; ++i) depth[i] = 1;
    MalumCanvas canvas = {&color[0][0], depth, 8, 8, 11};
    malum_triangle(canvas, v, &light, true);
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 11; ++x) {
            assert(color[y][x] == (x + y < 8 ? 0x7fff0000 : 0));
            if (x < 8) assert(depth[8*y + x] == (x + y < 8 ? 0 : 1));
        }
    }

    v[1].r = v[2].r = 0;
    v[1].g = v[2].b = 1;
    malum_triangle(canvas, v, &light, false);
    assert(color[0][0] == 0x7fff0000); // strict depth
    for (int k = 0; k < 3; ++k) v[k].z = -.5f;
    malum_triangle(canvas, v, &light, true);
    assert(color[0][0] == 0xffdf0f0f && depth[0] == -.5f);
    assert(color[7][0] == 0xff00ef0f);
    MalumVertex reversed[] = {v[2], v[1], v[0]};
    depth[0] = 1;
    malum_triangle(canvas, reversed, &light, true);
    assert(depth[0] == 1);
    light.mvp[15] = .079f;
    malum_triangle(canvas, reversed, &light, false);
    assert(depth[0] == 1);
    light.mvp[15] = 1;
    malum_triangle(canvas, reversed, &light, false);
    assert(depth[0] == -.5f);
    v[0].nz = 1;
    MalumProjected p;
    assert(malum_project(&p, v, &light, 8, 8));
    assert(p.bgr[2] == 1 && p.bgr[0] > .19f && p.bgr[0] < .20f);
}

int main(void) {
    triangles();
    puts("Triangle coverage, lighting and depth passed");
}
