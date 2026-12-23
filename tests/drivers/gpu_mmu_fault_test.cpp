#include "v3d_mmu_fault.hpp"
#include <cassert>
#include <cstring>

using namespace malum::v3d;

namespace {

constexpr uint32_t kCap = 1u << 3, kPti = 1u << 4, kWrv = 1u << 5, kErrors = kCap | kPti | kWrv;

// A GPU whose page-table fault status is raised again as soon as it is cleared, until the
// job completes after `done_after` waits that saw no fault.
struct StormGpu {
    uint32_t extra = 0;      // HUB bits raised with every fault
    unsigned done_after = 1; // fault-free waits until the completion bit
    unsigned waits = 0, masked_waits = 0, settles = 0;
    bool timeout = false; // the job never completes
    uint64_t clock = 0;

    bool wait(uint32_t mask, uint32_t poll, uint32_t &hub) {
        ++waits;
        clock += 10;
        if (mask & kPti) {
            hub = kPti | (extra & mask);
            return true;
        }
        ++masked_waits;
        hub = 0;
        if (timeout || --done_after) {
            clock += poll;
            return false;
        }
        return true;
    }
};

struct Run {
    bool got;
    uint32_t hub;
};

Run run(SoftFaults &soft, StormGpu &gpu, bool control_list, uint32_t poll_us = 500000) {
    uint32_t last_hub = 0;
    const bool got = wait_past_faults(
        soft, control_list, kPti, kErrors, poll_us, [&] { return gpu.clock; },
        [&](uint32_t mask, uint32_t poll, uint32_t &hub) {
            const bool g = gpu.wait(mask, poll, hub);
            last_hub = hub;
            return g;
        },
        [&](uint32_t &hub) {
            if (!soft.absorbable(hub, kPti, kErrors, control_list)) return false;
            hub &= ~kPti;
            soft.take();
            last_hub = hub;
            return hub == 0;
        },
        [&] { ++gpu.settles; });
    return {got, last_hub};
}

} // namespace

static void storm_is_bounded() {
    SoftFaults soft{};
    soft.begin(41);
    StormGpu gpu;
    const Run r = run(soft, gpu, true);
    assert(r.got && r.hub == 0);
    assert(soft.absorbed == SoftFaults::kSoftFaultWakes && soft.total == 8 && soft.jobs == 1 &&
           soft.muted == 1);
    assert(gpu.waits == 9 && gpu.masked_waits == 1 && gpu.settles == 1);
    // Later waits of the same job start masked, and still settle what latched.
    StormGpu more;
    assert(run(soft, more, true).got && more.waits == 1 && more.settles == 1 && soft.total == 8);
    // The next job gets its own budget.
    soft.begin(42);
    StormGpu next;
    assert(run(soft, next, true).got && soft.total == 16 && soft.jobs == 2 && soft.muted == 2);
}

static void deadline_is_kept() {
    SoftFaults soft{};
    soft.begin(7);
    StormGpu gpu;
    gpu.timeout = true;
    const Run r = run(soft, gpu, true, 500000);
    assert(!r.got);
    // Polling budget of the whole call: 8 absorbed wakes cost 80 us of it, not a fresh 500 ms.
    assert(gpu.clock <= 500000 + 100);
}

static void fatal_cases() {
    // pi5_v3d_mmu_fatal=1: the first fault ends the wait, as before.
    SoftFaults fatal{};
    fatal.fatal = true;
    fatal.begin(1);
    StormGpu a;
    Run r = run(fatal, a, true);
    assert(r.got && r.hub == kPti && a.waits == 1 && fatal.total == 0 && a.settles == 0);
    // Write and cap violations are never absorbed, even beside a page-table fault.
    static constexpr uint32_t violations[] = {kWrv, kCap};
    for (const uint32_t extra : violations) {
        SoftFaults soft{};
        soft.begin(2);
        StormGpu b;
        b.extra = extra;
        r = run(soft, b, true);
        assert(r.got && r.hub == (kPti | extra) && soft.total == 0);
    }
    // TFU and compute-only waits keep failing at once, and are never masked.
    SoftFaults soft{};
    soft.begin(3);
    soft.absorbed = SoftFaults::kSoftFaultWakes; // a muted render job ran before
    StormGpu c;
    r = run(soft, c, false);
    assert(r.got && r.hub == kPti && c.masked_waits == 0 && c.settles == 0);
}

static void reporting() {
    SoftFaults soft{};
    soft.begin(9);
    assert(soft.reported() == 0);
    for (int i = 0; i < 300; ++i)
        soft.take();
    assert(soft.reported() == 0xff && soft.jobs == 1 && soft.muted == 1);
    assert(!strcmp(fault_phase(true, true, false), "rendering+binning"));
    assert(!strcmp(fault_phase(true, false, true), "rendering+compute"));
    assert(!strcmp(fault_phase(false, true, false), "binning"));
    assert(!strcmp(fault_phase(true, false, false), "rendering"));
}

static void report() {
    // Job 41 faulted 0x40 bytes into buffer 7, which it lists, while it rendered beside a binning.
    constexpr SoftFaultReport r =
        soft_fault_report(41, 0x850af000u, 7, 0x40, MALUM_FAILF_IN_BO | MALUM_FAILF_LISTED,
                          fault_phase_bits(true, true, false));
    static_assert(r.seqno == 41 && r.address == 0x850af000u && r.buffer == ((0x40ull << 32) | 7));
    static_assert((r.flags & 0xffff) == (MALUM_FAILF_VA | MALUM_FAILF_IN_BO | MALUM_FAILF_LISTED));
    static_assert(r.flags >> 16 == (kFaultBinning | kFaultRendering));
    // The kinds of fault use neither the bits of a stopped list nor any other flag.
    constexpr unsigned kinds = MALUM_FAILF_WRITE | MALUM_FAILF_CAP;
    static_assert(!(kinds & (0xffu | (unsigned{MALUM_FAILF_WHERE_MASK} << MALUM_FAILF_WHERE_SHIFT))));
    static_assert(((failure_word(MALUM_FAIL_RCL_MMU, kinds, 0, 0) >> 16) & 0xffff) == kinds);
    // A new job starts without the address of the one before it.
    SoftFaults soft{};
    soft.address = 5;
    soft.phase = kFaultCompute;
    soft.begin(42);
    assert(!soft.address && !soft.phase);
}

int main() {
    report();
    storm_is_bounded();
    deadline_is_kept();
    fatal_cases();
    reporting();
    return 0;
}
