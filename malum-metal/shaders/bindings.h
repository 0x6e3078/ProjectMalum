#pragma once

// Persisted IDs in programs.sha256. Translate the Mesa
// compiler's enum at compile time. Only these bindings are consumed here.
enum {
    MALUM_LITERAL = 0,
    MALUM_VIEWPORT_X_SCALE = 2,
    MALUM_VIEWPORT_Y_SCALE = 3,
    MALUM_VIEWPORT_Z_OFFSET = 4,
    MALUM_VIEWPORT_Z_SCALE = 5,
    MALUM_TMU_CONFIG_P0 = 6,
    MALUM_TMU_CONFIG_P1 = 7,
    MALUM_SSBO_OFFSET = 19,
    MALUM_WORK_GROUP_BASE = 29,
    MALUM_INLINE_UBO = 37,
};
