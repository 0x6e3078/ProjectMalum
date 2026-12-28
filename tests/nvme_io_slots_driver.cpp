// SPDX-License-Identifier: MIT
/* Host test for NVMe I/O slot bookkeeping (core/kext/nvme_io_slots.hpp): a fake controller completes
 * commands in any order, the CQ wraps and flips its phase, strays are caught, resets fail what's left. */

#include <cstdint>
#include <cstdio>

#include "nvme_io_slots.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

using namespace malum::nvme::slots;

struct Cqe {
    uint32_t dw0, dw1;
    uint16_t sq_head, sq_id, cid, status;
};

constexpr uint32_t kDepth = 8u; /* small, so the CQ wraps often */
constexpr uint32_t kSlots = kDepth - 1u;

/* The controller's side of the CQ: posts entries with its own phase. */
struct FakeCq {
    Cqe cq[kDepth]{};
    uint32_t tail = 0u;
    uint8_t phase = 1u;
    void post(uint16_t cid, uint16_t status) {
        cq[tail].cid = cid;
        cq[tail].status = static_cast<uint16_t>((status << 1) | phase);
        if (++tail == kDepth) {
            tail = 0u;
            phase ^= 1u;
        }
    }
};

struct Host {
    uint16_t head = 0u;
    uint8_t phase = 1u;
    uint32_t strays = 0u;
    uint32_t reap(FakeCq &c, Table<kSlots> &t) {
        return malum::nvme::slots::reap(c.cq, kDepth, head, phase, t, strays, [] {});
    }
};

void fills_and_frees() {
    Table<kSlots> t{};
    int got[kSlots];
    for (uint32_t i = 0; i < kSlots; ++i) {
        got[i] = t.try_acquire();
        CHECK(got[i] == static_cast<int>(i));
    }
    CHECK(t.try_acquire() == -1);
    t.release(got[3]);
    CHECK(t.try_acquire() == 3);
}

void out_of_order_and_wrap() {
    Table<kSlots> t{};
    FakeCq c;
    Host h;
    /* 100 rounds of 7 commands completed in reverse order: the CQ wraps many times. */
    for (int round = 0; round < 100; ++round) {
        uint16_t cid[kSlots];
        for (uint32_t i = 0; i < kSlots; ++i) {
            const int s = t.try_acquire();
            CHECK(s == static_cast<int>(i));
            cid[i] = t.issue(s);
        }
        CHECK(t.in_flight() == kSlots);
        for (uint32_t i = kSlots; i-- > 0;)
            c.post(cid[i], i == 2u ? 0x4u : 0u);
        CHECK(h.reap(c, t) == kSlots);
        CHECK(h.reap(c, t) == 0u);
        for (uint32_t i = 0; i < kSlots; ++i) {
            CHECK(t.done(static_cast<int>(i)));
            CHECK(t.slots[i].status == (i == 2u ? 0x4u : 0u));
            t.release(static_cast<int>(i));
        }
    }
    CHECK(h.strays == 0u);
}

void partial_reaps() {
    Table<kSlots> t{};
    FakeCq c;
    Host h;
    const int a = t.try_acquire(), b = t.try_acquire();
    const uint16_t ca = t.issue(a), cb = t.issue(b);
    c.post(cb, 0u);
    CHECK(h.reap(c, t) == 1u);
    CHECK(t.done(b) && !t.done(a));
    c.post(ca, 0u);
    CHECK(h.reap(c, t) == 1u);
    CHECK(t.done(a));
}

/* The CPU may read an entry's command id before its phase bit. Only what is read after a barrier that
 * follows the phase bit is certain: the model shows the old id until then. */
void id_read_after_phase() {
    Table<kSlots> t{};
    FakeCq c;
    const int s = t.try_acquire();
    const uint16_t cid = t.issue(s);
    c.post(0x3Fu, 0u);
    uint16_t head = 0u;
    uint8_t phase = 1u;
    uint32_t strays = 0u;
    int barriers = 0;
    const uint32_t n = malum::nvme::slots::reap(c.cq, kDepth, head, phase, t, strays, [&] {
        if (++barriers == 2) c.cq[0].cid = cid;
    });
    CHECK(n == 1u && strays == 0u && t.done(s));
}

void strays_and_stale_cids() {
    Table<kSlots> t{};
    FakeCq c;
    Host h;
    const int s = t.try_acquire();
    const uint16_t old_cid = t.issue(s);
    c.post(old_cid, 0u);
    CHECK(h.reap(c, t) == 1u);
    t.release(s);
    /* The same slot reused: a late duplicate of its old CQE must not complete the new command. */
    CHECK(t.try_acquire() == s);
    const uint16_t new_cid = t.issue(s);
    CHECK(new_cid != old_cid && (new_cid & 0x3Fu) == static_cast<uint16_t>(s));
    c.post(old_cid, 0u);
    CHECK(h.reap(c, t) == 1u);
    CHECK(h.strays == 1u && !t.done(s));
    /* A CID for a slot that doesn't exist, and one for a free slot. */
    c.post(0x3Fu, 0u);
    c.post(static_cast<uint16_t>(5u), 0u);
    CHECK(h.reap(c, t) == 2u);
    CHECK(h.strays == 3u);
    c.post(new_cid, 0u);
    CHECK(h.reap(c, t) == 1u);
    CHECK(t.done(s) && t.slots[s].status == 0u);
}

void reset_fails_in_flight_only() {
    Table<kSlots> t{};
    FakeCq c;
    Host h;
    const int a = t.try_acquire(), b = t.try_acquire(), owned = t.try_acquire();
    const uint16_t ca = t.issue(a);
    t.issue(b);
    c.post(ca, 0u);
    CHECK(h.reap(c, t) == 1u);
    t.fail_issued();
    CHECK(t.done(a) && t.slots[a].status == 0u);             /* already completed: untouched */
    CHECK(t.done(b) && t.slots[b].status == kAborted);       /* in flight: aborted */
    CHECK(!t.done(owned) && t.slots[owned].state == kOwned); /* not yet issued: still the caller's */
    CHECK(t.in_flight() == 0u);
    /* The owner can still issue after the reset; a retry reuses its slot with a new CID. */
    const uint16_t retry = t.issue(b);
    CHECK(!t.done(b) && t.in_flight() == 1u);
    c.post(retry, 0u);
    CHECK(h.reap(c, t) == 1u && t.done(b) && t.slots[b].status == 0u);
}

void cid_sequence_wraps() {
    Table<kSlots> t{};
    const int s = t.try_acquire();
    uint16_t first = t.issue(s);
    for (int i = 0; i < 1023; ++i)
        CHECK(t.issue(s) != first);
    CHECK(t.issue(s) == first); /* after 1024 issues the 10-bit sequence repeats */
}

} // namespace

int main() {
    fills_and_frees();
    out_of_order_and_wrap();
    partial_reaps();
    id_read_after_phase();
    strays_and_stale_cids();
    reset_fails_in_flight_only();
    cid_sequence_wraps();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("nvme_io_slots: ok");
    return 0;
}
