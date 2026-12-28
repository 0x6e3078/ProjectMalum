/* Host tests for drivers/bcm2712/wifi_fast.hpp. */
#include "wifi_fast.hpp"

#include <cassert>
#include <vector>

using namespace malum::wifi_native;

static uint64_t covered(const std::vector<AdmaDescriptor> &d, unsigned n) {
    uint64_t total = 0;
    for (unsigned i = 0; i < n; ++i) {
        assert((d[i].control & 0x21u) == 0x21u);
        assert(((d[i].control & 2u) != 0) == (i + 1 == n)); // only the last one ends the list
        total += d[i].length ? d[i].length : 65536u;
    }
    return total;
}

int main() {
    assert(fast_options(false, 63) == 13); // the measured sum; 0 has to be asked for
    assert(fast_options(true, 0) == 0 && fast_options(true, 0xffffffffu) == kFastAll);

    // Data errors step down one option at a time, and an option does not come back on a restart.
    FastLink link;
    link.allow(kFastAll);
    link.data_error();
    assert(!link.on(kFastDdr50) && link.on(kFastDma) && link.on(kFastIrq));
    link.allow(kFastAll);
    assert(!link.on(kFastDdr50));
    link.data_error();
    assert(!link.on(kFastDma) && link.on(kFastBusy));
    link.data_error();
    link.allow(kFastAll);
    assert(!link.on(kFastDdr50) && !link.on(kFastDma) && link.on(kFastBlockAck));

    std::vector<AdmaDescriptor> d(16);
    const DmaSegment two[]{{0x140004000ull, 16384}, {0x23fffc000ull, 16384}};
    unsigned n = build_adma(d.data(), 16, two, 2, 512);
    assert(n == 1 && covered(d, n) == 512 && d[0].low == 0x40004000u && d[0].high == 1);
    n = build_adma(d.data(), 16, two, 2, 16384 + 1536);
    assert(n == 2 && covered(d, n) == 16384 + 1536 && d[1].length == 1536 && d[1].high == 2);
    n = build_adma(d.data(), 16, two, 2, 32768);
    assert(n == 2 && covered(d, n) == 32768);
    assert(!build_adma(d.data(), 16, two, 2, 32772)); // longer than the buffer
    assert(!build_adma(d.data(), 1, two, 2, 32768));  // table too small
    assert(!build_adma(d.data(), 16, two, 2, 0) && !build_adma(d.data(), 16, two, 2, 514));
    const DmaSegment big[]{{0x1000, 3 * 65536}};
    n = build_adma(d.data(), 16, big, 1, 2 * 65536 + 4);
    assert(n == 3 && d[0].length == 0 && covered(d, n) == 2 * 65536 + 4);
    const DmaSegment odd[]{{0x1002, 4096}};
    assert(!build_adma(d.data(), 16, odd, 1, 512));

    // Every data line toggles, and successive rounds differ.
    for (uint32_t round = 0; round < 32; ++round) {
        uint32_t ones = 0, zeros = 0, same = 0;
        for (uint32_t w = 0; w < 512; ++w) {
            ones |= link_pattern(round, w);
            zeros |= ~link_pattern(round, w);
            same += link_pattern(round, w) == link_pattern(round + 1, w);
        }
        uint32_t line1 = 0, line0 = 0;
        for (unsigned nibble = 0; nibble < 8; ++nibble) {
            line1 |= (ones >> (4 * nibble)) & 15u;
            line0 |= (zeros >> (4 * nibble)) & 15u;
        }
        assert(line1 == 15u && line0 == 15u && same < 8);
    }
    return 0;
}
