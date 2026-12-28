/* Host unit-test driver for drivers/rp1/eth_tx.hpp (RP1 GEM TX ring, bounce pool,
 * page-boundary splitter, and per-reason submit/reclaim/HW error counters). */

#include "eth_tx.hpp"

#include <cstdio>
#include <cstring>

namespace {

using namespace malum::eth_tx;

bool expect(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        return false;
    }
    return true;
}

bool case_ring_math_wrap() {
    if (!expect(ring_used(0u, 0u) == 0u, "empty ring used == 0")) return false;
    if (!expect(ring_avail(0u, 0u) == kTxRingSize - 1u, "empty ring avail == N-1")) return false;

    if (!expect(ring_used(10u, 0u) == 10u, "simple used == 10")) return false;
    if (!expect(ring_avail(10u, 0u) == kTxRingSize - 11u, "simple avail == N-11")) return false;

    /* Wrap-around: tail=1020, head=5 -> 4 + 5 = 9 descriptors used */
    if (!expect(ring_used(5u, 1020u) == 9u, "wrap used == 9")) return false;
    if (!expect(ring_avail(5u, 1020u) == kTxRingSize - 10u, "wrap avail")) return false;

    /* Full ring: head = tail - 1 mod N */
    if (!expect(ring_used(1023u, 0u) == kTxRingSize - 1u, "full ring used == N-1")) return false;
    if (!expect(ring_avail(1023u, 0u) == 0u, "full ring avail == 0")) return false;
    if (!expect(ring_used(41u, 42u) == kTxRingSize - 1u, "wrapped full ring used == N-1")) return false;
    if (!expect(ring_avail(41u, 42u) == 0u, "wrapped full ring avail == 0")) return false;
    return true;
}

bool case_bounce_pool_alloc_free() {
    BouncePool pool{};
    if (!expect(pool.in_use() == 0u, "initial in_use == 0")) return false;
    if (!expect(pool.has_free(), "initial has_free")) return false;

    uint8_t slots[kTxLinSlots]{};
    for (uint32_t i = 0; i < kTxLinSlots; ++i) {
        slots[i] = pool.alloc();
        if (!expect(slots[i] == i, "sequential slot alloc")) return false;
    }
    if (!expect(pool.in_use() == kTxLinSlots, "full pool in_use == kTxLinSlots")) return false;
    if (!expect(!pool.has_free(), "full pool !has_free")) return false;
    if (!expect(pool.alloc() == kTxLinNoSlot, "exhausted pool returns kTxLinNoSlot")) return false;

    /* Free slot 3 and slot 6, then reallocate */
    pool.free(3u);
    pool.free(6u);
    if (!expect(pool.in_use() == kTxLinSlots - 2u, "in_use after 2 frees")) return false;
    if (!expect(pool.alloc() == 3u, "reallocates lowest free slot 3")) return false;
    if (!expect(pool.alloc() == 6u, "reallocates slot 6")) return false;
    if (!expect(pool.alloc() == kTxLinNoSlot, "full again")) return false;

    /* Freeing kTxLinNoSlot or out-of-range index must be a safe no-op */
    pool.free(kTxLinNoSlot);
    pool.free(kTxLinSlots);
    if (!expect(pool.in_use() == kTxLinSlots, "invalid free does not corrupt mask")) return false;

    for (uint32_t i = 0; i < kTxLinSlots; ++i)
        pool.free(static_cast<uint8_t>(i));
    if (!expect(pool.in_use() == 0u, "all freed -> in_use == 0")) return false;
    return true;
}

bool case_check_submit_reasons() {
    BouncePool pool{};
    if (!expect(check_submit(0u, 0u, 0u, false, pool) == SubmitBlock::ZeroSegs, "zero segs")) return false;
    if (!expect(check_submit(0u, 0u, 4u, false, pool) == SubmitBlock::Ready, "normal ready")) return false;

    /* Ring almost full: 2 slots left, need 3 -> RingFull */
    const uint32_t head = kTxRingSize - 3u;
    if (!expect(check_submit(head, 0u, 2u, false, pool) == SubmitBlock::Ready, "exact fit ready"))
        return false;
    if (!expect(check_submit(head, 0u, 3u, false, pool) == SubmitBlock::RingFull, "over avail -> RingFull"))
        return false;

    /* Fill bounce pool; non-linear still Ready, linear -> LinBusy */
    for (uint32_t i = 0; i < kTxLinSlots; ++i)
        (void)pool.alloc();
    if (!expect(check_submit(0u, 0u, 2u, false, pool) == SubmitBlock::Ready,
                "zero-copy unaffected by full bounce pool"))
        return false;
    if (!expect(check_submit(0u, 0u, 1u, true, pool) == SubmitBlock::LinBusy,
                "linear with full bounce pool -> LinBusy"))
        return false;

    /* RingFull takes precedence over LinBusy when ring has 0 descriptors */
    if (!expect(check_submit(kTxRingSize - 1u, 0u, 1u, true, pool) == SubmitBlock::RingFull,
                "RingFull checked before LinBusy"))
        return false;
    return true;
}

bool case_tsr_and_desc_errors() {
    Counters c{};
    /* Normal TSR bits (UBR, TGO, COMP) must NOT count as errors */
    record_tsr(c, kTsrUbr | kTsrTgo | kTsrComp);
    if (!expect(c.total_hw_errors() == 0u, "normal TSR bits produce 0 errors")) return false;

    /* Individual TSR error bits, including bit 8 HRESP */
    record_tsr(c, kTsrUnd);
    record_tsr(c, kTsrTfc);
    record_tsr(c, kTsrHresp);
    record_tsr(c, kTsrRle);
    record_tsr(c, kTsrCol);
    if (!expect(c.hw_tsr_und == 1u, "hw_tsr_und == 1")) return false;
    if (!expect(c.hw_tsr_tfc == 1u, "hw_tsr_tfc == 1")) return false;
    if (!expect(c.hw_tsr_hresp == 1u, "hw_tsr_hresp == 1")) return false;
    if (!expect(c.hw_tsr_rle == 1u, "hw_tsr_rle == 1")) return false;
    if (!expect(c.hw_tsr_col == 1u, "hw_tsr_col == 1")) return false;
    if (!expect(c.total_hw_errors() == 5u, "total_hw_errors == 5")) return false;

    /* Descriptor status checks */
    if (!expect(!record_desc_status(c, kTxCtrlUsed | kTxCtrlLast | 1500u), "clean desc -> false"))
        return false;
    if (!expect(!record_desc_status(c, 0x8040802au) && !record_desc_status(c, 0x80600036u),
                "ARP and ping have no TCP checksum to make: not an error"))
        return false;
    if (!expect(c.hw_desc_err == 0u, "clean desc does not increment hw_desc_err")) return false;

    if (!expect(record_desc_status(c, kTxCtrlUsed | kTxCtrlUnd), "TX_UND desc -> true")) return false;
    if (!expect(record_desc_status(c, kTxCtrlUsed | kTxCtrlExhausted), "TX_EXHAUSTED desc -> true"))
        return false;
    if (!expect(record_desc_status(c, kTxCtrlUsed | (3u << 20)), "TX_CSUM_ERR desc -> true")) return false;
    if (!expect(c.hw_desc_err == 3u, "hw_desc_err == 3")) return false;
    if (!expect(c.total_hw_errors() == 8u, "total_hw_errors == 8")) return false;

    /* Drop accounting matches Oerrs */
    c.drop_not_running = 7u;
    c.drop_bad_len = 1u;
    c.drop_zero_segs = 2u;
    c.drop_ring_full = 3u;
    c.drop_lin_busy = 4u;
    if (!expect(c.total_drops() == 10u, "total_drops excludes drop_not_running")) return false;
    return true;
}

bool case_page_split_segments() {
    constexpr size_t kPage = 16384u;
    uintptr_t vas[8]{};
    uint32_t lens[8]{};
    uint32_t count = 0u;
    bool crossed = false;

    /* Single page: 0x1000..0x15DC (1500 B) -> 1 chunk, no crossing */
    if (!expect(split_page_chunks(0x1000u, 1500u, kPage, vas, lens, 8u, count, crossed), "single page ok"))
        return false;
    if (!expect(count == 1u && !crossed && vas[0] == 0x1000u && lens[0] == 1500u, "single page values"))
        return false;

    /* Exact end of page: 0x3F00..0x4000 (256 B) -> 1 chunk, no crossing */
    if (!expect(split_page_chunks(0x3F00u, 256u, kPage, vas, lens, 8u, count, crossed), "exact page end ok"))
        return false;
    if (!expect(count == 1u && !crossed && vas[0] == 0x3F00u && lens[0] == 256u, "exact page end values"))
        return false;

    /* Crosses 16 KiB boundary: 0x3F00 + 600 B -> [0x3F00, 256] + [0x4000, 344] */
    if (!expect(split_page_chunks(0x3F00u, 600u, kPage, vas, lens, 8u, count, crossed), "2-page split ok"))
        return false;
    if (!expect(count == 2u && crossed && vas[0] == 0x3F00u && lens[0] == 256u && vas[1] == 0x4000u &&
                    lens[1] == 344u,
                "2-page split values"))
        return false;

    /* Overflow when max_chunks == 1 for a 2-page crossing */
    if (!expect(!split_page_chunks(0x3F00u, 600u, kPage, vas, lens, 1u, count, crossed),
                "overflow returns false"))
        return false;
    if (!expect(crossed, "overflow still marks crossed")) return false;
    return true;
}

bool case_burst_reclaim_simulation() {
    Counters c{};
    BouncePool pool{};
    uint32_t head = 0u;
    uint32_t tail = 0u;

    struct Frame {
        uint16_t descs;
        uint8_t lin_slot;
    };
    Frame ring[kTxRingSize]{};

    auto reclaim_some = [&](uint32_t max_frames) {
        uint32_t n = 0u;
        while (tail != head && n < max_frames) {
            const Frame f = ring[tail];
            pool.free(f.lin_slot);
            tail = (tail + f.descs) & (kTxRingSize - 1u);
            c.reclaim_frames++;
            c.reclaim_descs += f.descs;
            n++;
        }
    };

    /* Simulate 2000 high-rate frames (mix of 3-seg SG and occasional linearized frames) */
    for (uint32_t i = 0; i < 2000u; ++i) {
        const bool need_lin = (i % 17u) == 0u;
        const uint32_t need = need_lin ? 1u : 3u;
        uint32_t spins = 0u;
        while (check_submit(head, tail, need, need_lin, pool) != SubmitBlock::Ready &&
               spins < kTxWaitRounds) {
            reclaim_some(8u);
            spins++;
            c.submit_waits++;
        }
        const SubmitBlock blk = check_submit(head, tail, need, need_lin, pool);
        if (!expect(blk == SubmitBlock::Ready, "burst frame ready after reclaim")) return false;
        if (spins > 0u) c.submit_wait_ok++;

        uint8_t slot = kTxLinNoSlot;
        if (need_lin) {
            slot = pool.alloc();
            if (!expect(slot != kTxLinNoSlot, "bounce slot allocated")) return false;
            c.submit_linear++;
        }
        ring[head] = {static_cast<uint16_t>(need), slot};
        head = (head + need) & (kTxRingSize - 1u);
        c.submit_ok++;
        record_high_water(c, ring_used(head, tail), pool.in_use());

        if ((i % 32u) == 31u) reclaim_some(16u);
    }
    reclaim_some(2000u);

    if (!expect(head == tail, "all frames reclaimed")) return false;
    if (!expect(pool.in_use() == 0u, "all bounce slots freed")) return false;
    if (!expect(c.submit_ok == 2000u && c.reclaim_frames == 2000u, "2000 submitted & reclaimed"))
        return false;
    if (!expect(c.total_drops() == 0u, "zero drops under burst")) return false;
    if (!expect(c.ring_high_water > 0u && c.ring_high_water <= kTxRingSize - 1u, "valid ring high water"))
        return false;
    if (!expect(c.lin_high_water > 0u && c.lin_high_water <= kTxLinSlots, "valid lin high water"))
        return false;
    return true;
}

bool case_log_rate_limit() {
    if (!expect(!should_log_event(0u), "0 does not log")) return false;
    for (uint64_t i = 1u; i <= 8u; ++i) {
        if (!expect(should_log_event(i), "1..8 always log")) return false;
    }
    if (!expect(!should_log_event(9u), "9 suppressed")) return false;
    if (!expect(!should_log_event(15u), "15 suppressed")) return false;
    if (!expect(should_log_event(16u), "16 logs")) return false;
    if (!expect(!should_log_event(17u), "17 suppressed")) return false;
    if (!expect(should_log_event(32u), "32 logs")) return false;
    if (!expect(should_log_event(1024u), "1024 logs")) return false;
    if (!expect(!should_log_event(1025u), "1025 suppressed")) return false;
    return true;
}

bool case_stalled_tx_restart() {
    const uint32_t hw_owned = 1514u | kTxCtrlLast; /* USED clear: still the GEM's */
    const uint32_t done = hw_owned | kTxCtrlUsed;
    /* Queued, oldest still hardware-owned, no progress, TGO clear: restart. */
    if (!expect(tx_needs_restart(0u, 5u, 3u, hw_owned, 0u), "idle GEM with queued frames restarts"))
        return false;
    if (!expect(tx_needs_restart(kTsrUbr, 5u, 3u, hw_owned, 0u), "UBR set, TGO clear restarts")) return false;
    /* Any sign of life means no restart. */
    if (!expect(!tx_needs_restart(kTsrTgo, 5u, 3u, hw_owned, 0u), "TGO set: busy")) return false;
    if (!expect(!tx_needs_restart(0u, 5u, 3u, hw_owned, 2u), "reclaimed this pass")) return false;
    if (!expect(!tx_needs_restart(0u, 5u, 3u, done, 0u), "oldest already completed")) return false;
    if (!expect(!tx_needs_restart(0u, 3u, 3u, hw_owned, 0u), "empty ring")) return false;
    /* Wrapped ring is treated the same. */
    if (!expect(tx_needs_restart(0u, 2u, kTxRingSize - 2u, hw_owned, 0u), "wrapped queued ring restarts"))
        return false;
    Counters c{};
    c.tx_restarts = 3u;
    if (!expect(c.total_hw_errors() == 0u && c.total_drops() == 0u, "restarts are not counted as errors"))
        return false;
    return true;
}

bool case_queue_limit_and_moderation() {
    if (!expect(queue_limit(1000u) == 250000u && queue_limit(100u) == 25000u, "2 ms on the wire"))
        return false;
    if (!expect(queue_limit(10u) >= 10u * 1514u && queue_limit(0u) != 0u, "slow links keep ten frames"))
        return false;
    const uint32_t limit = queue_limit(1000u);
    if (!expect(!queue_long(0u, 1514u, 100u), "an empty queue always takes a frame")) return false;
    if (!expect(!queue_long(limit - 1514u, 1514u, limit), "exact fit")) return false;
    if (!expect(queue_long(limit - 1513u, 1514u, limit), "one byte over")) return false;
    if (!expect(!queue_long(limit * 2u, 66u, limit), "acknowledgements pass")) return false;
    if (!expect(moderation(0u) == 0u && moderation(2000u) == 0u, "a quiet link is not delayed")) return false;
    uint32_t before = 0u;
    for (uint32_t pps = 0; pps < 2000000u; pps += 1000u) {
        const uint32_t m = moderation(pps);
        if (!expect(m >= before && m <= 255u, "monotonic, fits the register")) return false;
        before = m;
    }
    /* Smallest frames at line rate: 1.488 million a second must not fill the 512-entry ring in one delay. */
    return expect(1488095.0 * moderation(1488095u) * 0.8e-6 < 512 / 2, "ring outlasts the delay");
}

struct CaseEntry {
    const char *name;
    bool (*fn)();
};

constexpr CaseEntry kCases[] = {
    {"ring_math_wrap", case_ring_math_wrap},
    {"bounce_pool_alloc_free", case_bounce_pool_alloc_free},
    {"check_submit_reasons", case_check_submit_reasons},
    {"tsr_and_desc_errors", case_tsr_and_desc_errors},
    {"page_split_segments", case_page_split_segments},
    {"burst_reclaim_simulation", case_burst_reclaim_simulation},
    {"log_rate_limit", case_log_rate_limit},
    {"stalled_tx_restart", case_stalled_tx_restart},
    {"queue_limit_and_moderation", case_queue_limit_and_moderation},
};

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        for (const auto &c : kCases)
            std::printf("%s\n", c.name);
        return 0;
    }
    for (const auto &c : kCases) {
        if (std::strcmp(argv[1], c.name) == 0) {
            return c.fn() ? 0 : 1;
        }
    }
    std::fprintf(stderr, "unknown case: %s\n", argv[1]);
    return 2;
}
