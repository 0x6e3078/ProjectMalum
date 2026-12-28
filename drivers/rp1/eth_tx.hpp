#pragma once
/* Pure RP1 Cadence GEM TX ring, bounce-pool, page-boundary splitter, and per-reason
 * submit/reclaim/hardware-error counter logic shared by eth_rp1_macb.cpp and host tests. */

#include <stddef.h>
#include <stdint.h>

namespace malum::eth_tx {

/* Full 16 KiB ARM64 page holds 1024 x 16-byte 64-bit GEM TX descriptors (no extra page). */
inline constexpr uint32_t kTxRingSize = 1024u;
inline constexpr uint32_t kTxMaxSegs = 24u;

/* 64 KiB (4 x 16 KiB contiguous pages) holds 32 x 2 KiB TX linearize bounce slots. */
inline constexpr uint32_t kTxLinSlots = 32u;
inline constexpr uint32_t kTxLinSlotSize = 2048u;
inline constexpr uint8_t kTxLinNoSlot = 0xFFu;
/* The frame lies in the raw transmit pool (raw_tx, for the network disk). The ring completes in
 * order, so that pool needs only a fill count. */
inline constexpr uint8_t kTxRawSlot = 0xFEu;
inline constexpr uint32_t kTxRawFrames = 128u;

inline constexpr uint32_t kTxMinFrameLen = 14u;
inline constexpr uint32_t kTxMaxFrameLen = 1522u;

/* A sender that finds the queue full sleeps this long before it looks again, and gives up after 20 ms. */
inline constexpr uint32_t kTxWaitUs = 500u;
inline constexpr uint32_t kTxWaitRounds = 40u;
/* Below this many descriptors a sender leaves finished frames to the worker. */
inline constexpr uint32_t kTxLazyReclaim = 64u;
/* Frames up to this size (acknowledgements, ping) are never held back by the queue limit. */
inline constexpr uint32_t kTxSmallFrame = 256u;

/* Cadence GEM Transmit Status Register (TSR, offset 0x0014) bits. */
inline constexpr uint32_t kTsrUbr = (1u << 0);   /* Used bit read */
inline constexpr uint32_t kTsrCol = (1u << 1);   /* Collision occurred */
inline constexpr uint32_t kTsrRle = (1u << 2);   /* Retry limit exceeded */
inline constexpr uint32_t kTsrTgo = (1u << 3);   /* Transmit go (RO) */
inline constexpr uint32_t kTsrTfc = (1u << 4);   /* TX frame corruption / AHB/AXI error */
inline constexpr uint32_t kTsrComp = (1u << 5);  /* Transmit complete */
inline constexpr uint32_t kTsrUnd = (1u << 6);   /* Transmit underrun */
inline constexpr uint32_t kTsrHresp = (1u << 8); /* HRESP not OK */
inline constexpr uint32_t kTsrClearMask = 0x1FFu;
inline constexpr uint32_t kTsrErrorMask = kTsrCol | kTsrRle | kTsrTfc | kTsrUnd | kTsrHresp;

/* Cadence GEM TX descriptor ctrl bits. */
inline constexpr uint32_t kTxCtrlLast = (1u << 15);
inline constexpr uint32_t kTxCtrlCsumErrMask = (0x7u << 20);
inline constexpr uint32_t kTxCtrlLateCol = (1u << 26);
inline constexpr uint32_t kTxCtrlExhausted = (1u << 27);
inline constexpr uint32_t kTxCtrlUnd = (1u << 28);
inline constexpr uint32_t kTxCtrlRle = (1u << 29);
inline constexpr uint32_t kTxCtrlWrap = (1u << 30);
inline constexpr uint32_t kTxCtrlUsed = (1u << 31);
inline constexpr uint32_t kTxCtrlErrMask =
    kTxCtrlRle | kTxCtrlUnd | kTxCtrlExhausted | kTxCtrlLateCol | kTxCtrlCsumErrMask;

enum class LinearReason : uint8_t {
    None = 0u,
    TooManySegs = 1u,
    BadPa = 2u,
    PageCrossOverflow = 3u,
};

enum class SubmitBlock : uint8_t {
    Ready = 0u,
    ZeroSegs = 1u,
    RingFull = 2u,
    LinBusy = 3u,
    QueueLong = 4u,
    Down = 5u,
};

struct Counters {
    uint64_t submit_ok;
    uint64_t submit_linear;
    uint64_t submit_wait_ok;
    uint64_t submit_waits;
    uint64_t gso_frames; /* large frames from macOS, cut into gso_segments */
    uint64_t gso_segments;
    uint64_t gso_refused;
    uint64_t linear_too_many_segs;
    uint64_t linear_bad_pa;
    uint64_t linear_page_cross;
    uint64_t drop_not_running;
    uint64_t drop_bad_len;
    uint64_t drop_zero_segs;
    uint64_t drop_ring_full;
    uint64_t drop_lin_busy;
    uint64_t reclaim_frames;
    uint64_t reclaim_descs;
    uint64_t hw_tsr_und;
    uint64_t hw_tsr_tfc;
    uint64_t hw_tsr_hresp;
    uint64_t hw_tsr_rle;
    uint64_t hw_tsr_col;
    uint64_t hw_desc_err;
    uint64_t tx_restarts; /* TSTART re-issued because the GEM sat idle with frames queued */
    uint32_t ring_high_water;
    uint32_t lin_high_water;

    /* Exact sum of reasons that increment ifnet errors_out (Oerrs). */
    constexpr uint64_t total_drops() const noexcept {
        return drop_bad_len + drop_zero_segs + drop_ring_full + drop_lin_busy + gso_refused;
    }

    constexpr uint64_t total_hw_errors() const noexcept {
        return hw_tsr_und + hw_tsr_tfc + hw_tsr_hresp + hw_tsr_rle + hw_tsr_col + hw_desc_err;
    }
};

struct BouncePool {
    static_assert(kTxLinSlots <= 32u, "BouncePool bitmask holds up to 32 slots");
    static constexpr uint32_t kFullMask =
        (kTxLinSlots == 32u) ? ~0u : static_cast<uint32_t>((1ULL << kTxLinSlots) - 1ULL);
    uint32_t used_mask = 0u;

    constexpr uint8_t alloc() noexcept {
        for (uint8_t i = 0u; i < kTxLinSlots; ++i) {
            const uint32_t bit = 1u << i;
            if ((used_mask & bit) == 0u) {
                used_mask |= bit;
                return i;
            }
        }
        return kTxLinNoSlot;
    }

    constexpr void free(uint8_t slot) noexcept {
        if (slot < kTxLinSlots) {
            used_mask &= ~(1u << slot);
        }
    }

    constexpr uint32_t in_use() const noexcept {
        uint32_t n = 0u;
        for (uint8_t i = 0u; i < kTxLinSlots; ++i) {
            if ((used_mask & (1u << i)) != 0u) n++;
        }
        return n;
    }

    constexpr bool has_free() const noexcept { return used_mask != kFullMask; }
};

constexpr uint32_t ring_used(uint32_t head, uint32_t tail, uint32_t ring_size = kTxRingSize) noexcept {
    return (head - tail) & (ring_size - 1u);
}

constexpr uint32_t ring_avail(uint32_t head, uint32_t tail, uint32_t ring_size = kTxRingSize) noexcept {
    return (ring_size - 1u) - ring_used(head, tail, ring_size);
}

constexpr SubmitBlock check_submit(uint32_t head, uint32_t tail, uint32_t need_descs, bool need_linear,
                                   const BouncePool &pool, uint32_t ring_size = kTxRingSize) noexcept {
    if (need_descs == 0u) return SubmitBlock::ZeroSegs;
    if (need_descs > ring_avail(head, tail, ring_size)) return SubmitBlock::RingFull;
    if (need_linear && !pool.has_free()) return SubmitBlock::LinBusy;
    return SubmitBlock::Ready;
}

/* How many bytes may wait in the ring: 2 ms on the wire. More only makes everybody else's packets late. */
constexpr uint32_t queue_limit(uint32_t speed_mbps) noexcept {
    const uint32_t bytes = speed_mbps * 250u;
    return bytes > 16384u ? bytes : 16384u;
}

constexpr bool queue_long(uint32_t queued, uint32_t size, uint32_t limit) noexcept {
    return size > kTxSmallFrame && queued != 0u && queued + size > limit;
}

/* Interrupt moderation in the GEM's units of 800 ns, from the receive rate. A quiet link answers at once; at
 * full speed one interrupt covers several frames. The ring of 512 holds far more than 64 us of traffic. */
constexpr uint32_t moderation(uint32_t packets_per_second) noexcept {
    if (packets_per_second < 8000u) return 0u;
    return packets_per_second < 30000u ? 31u : 80u; /* 25 us, 64 us */
}

constexpr void record_tsr(Counters &c, uint32_t tsr) noexcept {
    if ((tsr & kTsrUnd) != 0u) c.hw_tsr_und++;
    if ((tsr & kTsrTfc) != 0u) c.hw_tsr_tfc++;
    if ((tsr & kTsrHresp) != 0u) c.hw_tsr_hresp++;
    if ((tsr & kTsrRle) != 0u) c.hw_tsr_rle++;
    if ((tsr & kTsrCol) != 0u) c.hw_tsr_col++;
}

/* Checksum status 4 (not IP: ARP) and 6 (not TCP or UDP: ping) only say that there was nothing to do. */
constexpr bool record_desc_status(Counters &c, uint32_t ctrl) noexcept {
    const uint32_t checksum = (ctrl & kTxCtrlCsumErrMask) >> 20;
    if (checksum == 4u || checksum == 6u) ctrl &= ~kTxCtrlCsumErrMask;
    if ((ctrl & kTxCtrlErrMask) == 0u) return false;
    c.hw_desc_err++;
    return true;
}

constexpr void record_high_water(Counters &c, uint32_t used_descs, uint32_t lin_used) noexcept {
    if (used_descs > c.ring_high_water) c.ring_high_water = used_descs;
    if (lin_used > c.lin_high_water) c.lin_high_water = lin_used;
}

/* Stalled transmitter: the GEM follows the ring until it reads a descriptor still marked USED,
 * then goes idle (TSR.TGO clear). If the driver filled that slot just after the GEM looked, or the
 * TSTART doorbell never arrived, frames sit queued with nothing to send them until the next
 * transmit. Seen from the reclaim loop that is: frames queued, the oldest one still owned by the
 * hardware (USED clear), no completions this pass, and TGO clear. Another TSTART resumes it; one
 * sent while the GEM is busy is ignored, so a false positive costs only a register write. */
constexpr bool tx_needs_restart(uint32_t tsr, uint32_t head, uint32_t tail, uint32_t tail_ctrl,
                                uint32_t reclaimed) noexcept {
    return head != tail && reclaimed == 0u && (tail_ctrl & kTxCtrlUsed) == 0u && (tsr & kTsrTgo) == 0u;
}

/* Log the first 8 occurrences and then powers of two so UART never floods at line rate. */
constexpr bool should_log_event(uint64_t count) noexcept {
    if (count == 0u) return false;
    if (count <= 8u) return true;
    return (count & (count - 1u)) == 0u;
}

/* Split a virtual buffer [va, va+len) at page_size boundaries so each chunk maps to a
 * single contiguous physical page before calling mbuf_data_to_physical(). Returns false
 * if more than max_chunks are required. */
constexpr bool split_page_chunks(uintptr_t va, size_t len, size_t page_size, uintptr_t *out_va,
                                 uint32_t *out_len, uint32_t max_chunks, uint32_t &out_count,
                                 bool &crossed_page) noexcept {
    out_count = 0u;
    crossed_page = false;
    if (len == 0u || page_size == 0u) return true;

    const size_t page_mask = page_size - 1u;
    uintptr_t cur = va;
    size_t rem = len;
    while (rem > 0u) {
        const size_t off = static_cast<size_t>(cur) & page_mask;
        const size_t avail_in_page = page_size - off;
        const size_t chunk = (rem < avail_in_page) ? rem : avail_in_page;
        if (chunk < rem) crossed_page = true;
        if (out_count >= max_chunks) return false;
        out_va[out_count] = cur;
        out_len[out_count] = static_cast<uint32_t>(chunk);
        out_count++;
        cur += chunk;
        rem -= chunk;
    }
    return true;
}

} // namespace malum::eth_tx
