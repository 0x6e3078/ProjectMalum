/* Project Malum: DarwinTV's air_metal.c opens the GPU through dtvdrm; here it is libdrm-xnu. */
#pragma once
#include "malum_drm_xnu.h"
static inline int dtvdrm_open(void) {
    return malum_drm_open();
}
static inline int dtvdrm_close(int fd) {
    malum_drm_close(fd);
    return 0;
}
