#include "v3d_failure.hpp"
#include <cassert>
#include <cstring>

using namespace ravyn::v3d;

static void addresses() {
    // The BCL faults of the 2026-12-17 logs: vio 0x00850af0 with a 40-bit VA space.
    static_assert(fault_address(0x00850af0u, 40) == 0x850af000u);
    static_assert(fault_address(0x12345678u, 32) == 0x12345678u);
    static_assert(fault_address(0x12345678u, 30) == 0x12345678u);
    static_assert(fault_address(0xffffffffu, 40) == 0xffffffff00ull);
}

static void words() {
    constexpr uint64_t w =
        failure_word(MALUM_FAIL_BCL_MMU, MALUM_FAILF_VA | MALUM_FAILF_PAST_BO, 0x12345, 0xabcdef);
    static_assert((w & 0xff) == MALUM_FAIL_BCL_MMU && ((w >> 8) & 0xff) == 0);
    static_assert(((w >> 16) & 0xffff) == (MALUM_FAILF_VA | MALUM_FAILF_PAST_BO));
    static_assert(((w >> 32) & 0xffff) == 0x2345 && (w >> 48) == 0xcdef);
    static_assert(int{MALUM_QUEUE_DETAIL} == int{MALUM_QUEUE_WORDS} && MALUM_QUEUE_DETAIL_WORDS == 10);
    unsigned mmu = 0, timeouts = 0;
    for (unsigned r = 0; r < MALUM_FAIL_COUNT; ++r) {
        assert(strcmp(malum_fail_name(r), "?") != 0);
        assert(!(mmu_failure(r) && timeout_failure(r)));
        mmu += mmu_failure(r);
        timeouts += timeout_failure(r);
    }
    assert(mmu == 4 && timeouts == 4);
    assert(!strcmp(malum_fail_name(MALUM_FAIL_COUNT), "?") && !strcmp(malum_fail_name(~0u), "?"));
    assert(!strcmp(malum_fail_name(MALUM_FAIL_RCL_TIMEOUT), "rcl-timeout"));
}

static void log_gate() {
    LogGate gate{3, 1000, 0, 0, 0};
    uint64_t skipped = 99;
    for (int i = 0; i < 3; ++i) {
        assert(gate.admit(10, skipped) && skipped == 0);
    }
    // A storm inside the interval prints nothing more.
    for (int i = 0; i < 100000; ++i)
        assert(!gate.admit(10 + static_cast<uint64_t>(i) / 1000, skipped));
    assert(gate.admit(1010, skipped) && skipped == 100000);
    assert(!gate.admit(1500, skipped));
    assert(gate.admit(2010, skipped) && skipped == 1);
    // Over a long storm the line count stays near burst + elapsed / interval.
    LogGate storm{16, 10000000, 0, 0, 0};
    unsigned lines = 0;
    for (uint64_t t = 0; t < 60000000; t += 50)
        lines += storm.admit(t, skipped);
    assert(lines == 16 + 5);
}

static void released() {
    ReleasedRanges<4> r{};
    assert(!r.find(0x1000));
    r.add(7, 0x10000, 0x2000);
    assert(r.find(0x10000)->handle == 7 && r.find(0x11fff)->handle == 7);
    assert(!r.find(0x12000) && !r.find(0xffff));
    r.add(9, 0x10000, 0x1000); // the newest release of a reused range wins
    assert(r.find(0x10800)->handle == 9 && r.find(0x11800)->handle == 7);
    for (uint32_t h = 20; h < 24; ++h)
        r.add(h, h << 20, 0x1000);
    assert(!r.find(0x10800)); // aged out
    assert(r.find(23u << 20)->handle == 23 && r.find(20u << 20)->handle == 20);
    r.next = 0xfffffffeu; // the index wraps without losing the newest
    r.add(30, 0x40000, 0x1000);
    r.add(31, 0x50000, 0x1000);
    r.add(32, 0x60000, 0x1000);
    assert(r.find(0x40000)->handle == 30 && r.find(0x60000)->handle == 32);
}

int main() {
    addresses();
    words();
    log_gate();
    released();
    return 0;
}
