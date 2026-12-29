// SPDX-License-Identifier: MIT
#include "rk3588_mali_sync.hpp"
using namespace malum::rk3588_mali;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) return __LINE__;                                                                        \
    } while (0)

int main() {
    SurfaceWriteTracker tr{};
    // Reject zero owner or zero surface ID
    CHECK(!tr.begin(0u, 10u) && !tr.begin(1u, 0u));
    CHECK(!tr.end(0u, 10u) && !tr.end(1u, 0u) && !tr.end(1u, 10u));

    // Nested begin/end on same surface by same owner
    CHECK(tr.begin(1u, 42u));
    CHECK(tr.begin(1u, 42u));
    const uint32_t s42 = 42u, s99 = 99u;
    CHECK(tr.any_busy(&s42, 1u) && !tr.any_busy(&s99, 1u));
    // Wrong owner cannot clear owner 1's write mark
    CHECK(!tr.end(2u, 42u) && tr.any_busy(&s42, 1u));
    CHECK(tr.end(1u, 42u) && tr.any_busy(&s42, 1u));
    CHECK(tr.end(1u, 42u) && !tr.any_busy(&s42, 1u));
    CHECK(!tr.end(1u, 42u));

    // Per-owner cap (kMaxPerOwner = 16) prevents one app from starving others
    for (uint32_t i = 1u; i <= SurfaceWriteTracker::kMaxPerOwner; ++i) {
        CHECK(tr.begin(10u, 100u + i));
    }
    CHECK(!tr.begin(10u, 200u));
    // Another owner can still register surfaces
    CHECK(tr.begin(20u, 200u));
    // Global cap (kMaxEntries = 64): fill remaining 47 slots across owners 20..50
    for (uint32_t i = 2u; i <= 16u; ++i)
        CHECK(tr.begin(20u, 200u + i));
    for (uint32_t i = 1u; i <= 16u; ++i)
        CHECK(tr.begin(30u, 300u + i));
    for (uint32_t i = 1u; i <= 16u; ++i)
        CHECK(tr.begin(40u, 400u + i));
    CHECK(tr.active_count() == SurfaceWriteTracker::kMaxEntries);
    CHECK(!tr.begin(50u, 500u));

    // drop_owner cleans all marks for a dying client
    CHECK(tr.drop_owner(10u) == 16u);
    CHECK(tr.active_count() == 48u);
    CHECK(tr.begin(50u, 500u));
    return 0;
}
