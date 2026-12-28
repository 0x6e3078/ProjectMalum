#include <assert.h>
#include <stdio.h>
#include "../../drivers/v3d71/metal/compositor/fragment_inputs.h"

int main(void) {
    uint8_t config[40] = {0};
    assert(!fragment_requires_air(NULL, 0));
    const uint8_t shapes[] = {11, 18, 21};
    for (unsigned i = 0; i < sizeof(shapes); ++i) {
        config[0] = config[16] = shapes[i];
        config[36] = 0;
        assert(!fragment_requires_air(config, sizeof(config)));
        config[36] = 1;
        assert(!fragment_requires_air(config, 36));
        assert(fragment_requires_air(config, sizeof(config)));
        config[0] = 0;
        assert(!fragment_requires_air(config, sizeof(config)));
        config[36] = 2;
        assert(fragment_requires_air(config, sizeof(config)));
        config[16] = 20;
        assert(!fragment_requires_air(config, sizeof(config)));
    }
    puts("PASS generic fragment routing for active image inputs");
}
