// SPDX-License-Identifier: MIT
#include "boot_glyph.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    uint16_t cells[256][14];
    for (unsigned c = 0; c < 256; ++c) {
        boot_glyph((uint8_t)c, cells[c]);
        unsigned ink = 0;
        for (unsigned y = 0; y < 14; ++y)
            ink |= cells[c][y];
        if (ink >= (1u << 10) || (!ink != (c == ' '))) {
            fprintf(stderr, "empty or clipped glyph %u\n", c);
            return 1;
        }
    }
    for (unsigned c = 0; c < 256; ++c) {
        unsigned expected = c;
        if (c >= 'a' && c <= 'z')
            expected = c - 'a' + 'A';
        else if (c < ' ' || c > '_')
            expected = '?';
        for (unsigned i = ' '; i <= '_'; ++i) {
            int equal = !memcmp(cells[c], cells[i], sizeof(cells[c]));
            if (equal != (expected == i)) {
                fprintf(stderr, "unexpected mapping %u to %u\n", c, i);
                return 1;
            }
        }
    }
    return 0;
}
