/* Host test of drivers/v3d71/metal/metallib_retag.h: which metallib headers the iOS Simulator's Metal
 * host retags as macOS, and what the retag changes. Headers are synthetic; the platform word and
 * target OS values are the ones seen on the simulator's CoreAnimation libraries and on macOS's. */
#include <stdio.h>
#include <string.h>

#include "metallib_retag.h"

static int failures = 0;
#define CHECK(c, what)                                                                             \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            printf("FAIL %s\n", what);                                                             \
            ++failures;                                                                            \
        } else {                                                                                   \
            printf("ok   %s\n", what);                                                             \
        }                                                                                          \
    } while (0)

/* "MTLB", platform word, version 2.4, file type 0, target OS, OS version major.minor, then body */
static void header(uint8_t *b, uint16_t platform, uint8_t os, uint16_t major, uint16_t minor) {
    memset(b, 0xa5, 64);
    memcpy(b, "MTLB", 4);
    b[4] = (uint8_t)platform;
    b[5] = (uint8_t)(platform >> 8);
    b[6] = 2;
    b[7] = 0;
    b[8] = 4;
    b[9] = 0;
    b[10] = 0;
    b[11] = os;
    b[12] = (uint8_t)major;
    b[13] = (uint8_t)(major >> 8);
    b[14] = (uint8_t)minor;
    b[15] = (uint8_t)(minor >> 8);
}

int main(void) {
    uint8_t b[64], ref[64];

    header(b, 0x8001, 0x81, 27, 2);
    memcpy(ref, b, sizeof(b));
    CHECK(!malum_mtlb_needs_macos_retag(b, sizeof(b)), "macOS library: no retag");
    CHECK(!malum_mtlb_retag_macos(b, sizeof(b)) && !memcmp(b, ref, sizeof(b)), "macOS library unchanged");

    header(b, 0x0001, 0x81, 27, 3);
    memcpy(ref, b, sizeof(b));
    CHECK(malum_mtlb_needs_macos_retag(b, sizeof(b)), "platform word 0x0001: retag");
    CHECK(malum_mtlb_retag_macos(b, sizeof(b)), "platform word 0x0001: retagged");
    CHECK(b[4] == 0x01 && b[5] == 0x80, "platform word becomes 0x8001");
    CHECK(b[11] == 0x81 && b[14] == 3 && b[15] == 0, "macOS target OS and version kept");
    CHECK(!memcmp(b + 16, ref + 16, sizeof(b) - 16) && !memcmp(b, ref, 5) && !memcmp(b + 6, ref + 6, 10),
          "only the platform word's high byte changes");
    CHECK(!malum_mtlb_needs_macos_retag(b, sizeof(b)), "retagged header needs no second retag");

    header(b, 0x8001, 0x87, 27, 3);
    memcpy(ref, b, sizeof(b));
    CHECK(malum_mtlb_needs_macos_retag(b, sizeof(b)), "iOS Simulator target OS: retag");
    CHECK(malum_mtlb_retag_macos(b, sizeof(b)), "iOS Simulator target OS: retagged");
    CHECK(b[11] == 0x81, "target OS 0x87 becomes 0x81");
    CHECK(b[12] == 27 && b[13] == 0 && b[14] == 0 && b[15] == 0, "OS version 27.3 becomes 27.0");
    CHECK(b[5] == 0x80 && !memcmp(b + 16, ref + 16, sizeof(b) - 16), "platform word and body kept");

    header(b, 0x0001, 0x07, 27, 3);
    CHECK(malum_mtlb_retag_macos(b, sizeof(b)) && b[5] == 0x80 && b[11] == 0x01,
          "both fields retagged; target OS flag bit kept clear");

    header(b, 0x0001, 0x81, 27, 3);
    CHECK(!malum_mtlb_needs_macos_retag(b, MALUM_MTLB_HEADER_MIN - 1), "short data: no retag");
    CHECK(!malum_mtlb_needs_macos_retag(NULL, sizeof(b)), "no data: no retag");
    b[3] = 'X';
    memcpy(ref, b, sizeof(b));
    CHECK(!malum_mtlb_retag_macos(b, sizeof(b)) && !memcmp(b, ref, sizeof(b)), "not a metallib: unchanged");

    printf("%d failures\n", failures);
    return failures ? 1 : 0;
}
