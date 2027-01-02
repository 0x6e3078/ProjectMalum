// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

struct mali_picture {
    uint32_t conn, sid, handle, width, height, pitch, format;
    uint8_t clean;
};

// Takes one retained texture. A null owner invalidates this surface until its swap.
void mali_picture_commit(struct mali_picture picture, void *owner);
void mali_picture_show(const struct mali_picture *picture, uint64_t swap);
