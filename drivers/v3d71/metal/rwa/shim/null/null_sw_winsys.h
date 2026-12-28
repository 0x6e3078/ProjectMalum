/* Project Malum: no software rasterizer in this build (the GPU is the only screen), so the null winsys is a stub. */
#pragma once
struct sw_winsys;
static inline struct sw_winsys *null_sw_create(void) {
    return 0;
}
