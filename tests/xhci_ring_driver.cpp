// SPDX-License-Identifier: MIT
/* Host test for the transfer rings of the xHCI driver. It compiles the driver's own ring functions (cut out of
 * xhci_rp1.cpp by test_xhci_ring.py) against a model controller that follows the cycle bit, as xHCI 1.1 section
 * 4.9.2 describes: it runs entries for as long as their cycle bit is its own, and never anything twice. */

#include <cstdint>
#include <cstdio>
#include <random>

namespace {

struct Trb {
    uint32_t p0, p1, status, ctrl;
};
constexpr uint32_t kRingTrbs = 64u, kTrbNormal = 1u, kTrbLink = 6u;
constexpr uint64_t kRingDma = 0x1000000000ULL;

#include "xhci_ring.inc"

struct Ring {
    Trb trb[kRingTrbs]{};
    uint32_t enq = 0u, deq = 0u;
    uint8_t pcs = 1u, ccs = 1u;
};

/* Queues one transfer of `need` entries as xhci_bulk_xfer does, rings the doorbell, and checks that the
 * controller runs exactly these entries. */
bool transfer(Ring &r, uint32_t id, uint32_t need) {
    ring_reserve(r.trb, kRingDma, r.enq, r.pcs, need);
    const uint32_t first = r.enq;
    for (uint32_t i = 0u; i < need; ++i)
        ring_push(r.trb, kRingDma, r.enq, r.pcs, id, i, 0u, kTrbNormal << 10);
    if (need > 1u && r.enq != first + need) return false; /* a chained transfer has to be in one piece */
    uint32_t done = 0u;
    for (uint32_t steps = 0u; steps < 2u * kRingTrbs; ++steps) {
        const Trb &t = r.trb[r.deq];
        if ((t.ctrl & 1u) != r.ccs) return done == need;
        const uint32_t type = (t.ctrl >> 10) & 0x3Fu;
        if (type == kTrbLink) {
            if (t.p0 != static_cast<uint32_t>(kRingDma) || t.p1 != static_cast<uint32_t>(kRingDma >> 32))
                return false;
            r.deq = 0u;
            r.ccs ^= 1u;
            continue;
        }
        if (type != kTrbNormal || t.p0 != id || t.p1 != done) return false; /* an old or an empty entry */
        ++done;
        if (++r.deq >= kRingTrbs) return false;
    }
    return false;
}

template <typename Next> bool run(const char *name, uint32_t transfers, Next next) {
    Ring r{};
    for (uint32_t i = 0u; i < transfers; ++i) {
        const uint32_t need = next(i);
        if (!transfer(r, i + 1u, need)) {
            std::fprintf(stderr, "FAIL %s: transfer %u of %u entries, ring at %u\n", name, i, need, r.enq);
            return false;
        }
    }
    return true;
}

} // namespace

int main() {
    bool ok = run("one entry each", 5000u, [](uint32_t) { return 1u; });
    ok &= run("commands and 120 KiB", 5000u, [](uint32_t i) { return i % 2u ? 2u : 1u; });
    ok &= run("commands and 256 KiB", 5000u, [](uint32_t i) { return i % 2u ? 4u : 1u; });
    /* A first lap that wraps early leaves empty entries behind, later laps leave old ones. */
    ok &= run("short lap, then long laps", 5000u, [](uint32_t i) { return i < 20u ? 3u : 1u; });
    for (uint32_t seed = 1u; seed <= 200u; ++seed) {
        std::mt19937 rnd(seed);
        ok &= run("commands and mixed sizes", 3000u,
                  [&](uint32_t i) { return i % 2u ? 1u + static_cast<uint32_t>(rnd() % 8u) : 1u; });
        if (!ok) break;
    }
    if (ok) std::puts("xhci ring: ok");
    return ok ? 0 : 1;
}
