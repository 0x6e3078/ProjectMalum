#pragma once

// V3D presents through mapped planes or display-directed swaps in commit.
static inline bool malum_scanout_mapped(void) {
    return true;
}

// Neither route needs a separate consumer of completed textures.
static inline void malum_scanout_publish(mach_port_t connection, MalumV3DTexture *texture, bool failed) {
    (void)connection;
    (void)texture;
    (void)failed;
}
