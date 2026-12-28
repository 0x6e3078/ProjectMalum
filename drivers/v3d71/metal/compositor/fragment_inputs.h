#pragma once
#include <stddef.h>
#include <stdint.h>

/* FragmentShaderConfig at fragment buffer 0 has two 16-byte image records.
 * Only active records count. The other slot may still describe a previous draw. */
static inline int fragment_requires_air(const uint8_t *config, size_t length) {
    if (!config || length < 40) return 0;
    for (unsigned i = 0; i < config[36] && i < 2; ++i) {
        switch (config[16 * i]) {
        case 11: /* continuous corner coverage */
        case 18: /* distance field */
        case 21: /* distance and normal */
            return 1;
        }
    }
    return 0;
}
