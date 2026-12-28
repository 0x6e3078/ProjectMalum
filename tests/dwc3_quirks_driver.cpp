/* Host test for drivers/rp1/dwc3_quirks.hpp (RP1 DWC3 global-register settings). */

#include <cstdint>
#include <cstdio>

#include "dwc3_quirks.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

using namespace malum::dwc3;

void identity() {
    CHECK(is_dwc_usb3(0x5533330bu)); // RP1
    CHECK(has_guctl1(0x5533330bu));
    CHECK(!has_guctl1(0x5533240au)); // before 2.50a
    CHECK(has_guctl1(0x5533250au));
    CHECK(!is_dwc_usb3(0x3331190au)); // DWC_usb31: different GTXTHRCFG layout
    CHECK(!has_guctl1(0x3331190au));
}

void pipe_limit() {
    // Limit 8 -> field 7 in bits 11:8; other bits untouched.
    CHECK(gsbuscfg1_with_pipe_limit(0u, kAxiPipeLimit) == (7u << 8));
    CHECK(gsbuscfg1_with_pipe_limit(0xFFFFFFFFu, kAxiPipeLimit) == (0xFFFFF0FFu | (7u << 8)));
    CHECK(gsbuscfg1_with_pipe_limit(0x00000300u, 16u) == (15u << 8));
    CHECK(gsbuscfg1_with_pipe_limit(0u, 1u) == 0u);
    CHECK(gsbuscfg1_with_pipe_limit(0u, 0u) == 0u); // clamped to the minimum limit of 1
    CHECK(gsbuscfg1_with_pipe_limit(0u, 99u) == (15u << 8));
    CHECK(((gsbuscfg1_with_pipe_limit(0u, kAxiPipeLimit) >> 8) & 0xFu) + 1u == kAxiPipeLimit);
    CHECK(kLegacyPipeField == 8u); // what was written before: a limit of 9
}

void tx_threshold() {
    const uint32_t v = gtxthrcfg_host(0u);
    CHECK((v & (1u << 29)) != 0u);
    CHECK(((v >> 24) & 0xFu) == 2u);
    CHECK(((v >> 16) & 0xFFu) == 8u);
    // Replaces both fields, keeps unrelated bits.
    const uint32_t w = gtxthrcfg_host(0xFFFFFFFFu);
    CHECK(((w >> 24) & 0xFu) == 2u && ((w >> 16) & 0xFFu) == 8u);
    CHECK((w & 0xC000FFFFu) == 0xC000FFFFu);
}

void guctl1_and_pipe() {
    const uint32_t g = guctl1_with_quirks(0x00000400u);
    CHECK(g == (0x00000400u | (1u << 15) | (1u << 16) | (1u << 17) | (1u << 19)));
    CHECK((g & (1u << 18)) == 0u); // HS NAK enhancement is not requested by the Pi 5 DT
    CHECK(pipectl_with_quirks(0x01000002u) == (0x01000002u | (1u << 28)));
}

} // namespace

int main() {
    identity();
    pipe_limit();
    tx_threshold();
    guctl1_and_pipe();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("dwc3_quirks: all checks passed");
    return 0;
}
