#pragma once
/*
 * Project Malum — Host-testable SDIO/SDPCM Wi-Fi datapath helpers
 *
 * Pure freestanding C++20 framing, PIO FIFO block streaming, word-copy,
 * backplane window diffing, and adaptive RX worker scheduling primitives
 * shared by sdio_bcm2712.cpp and wifi_bcm43455.cpp.
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::wifi_perf {

// Initial F2 FIFO read size (matches brcmfmac / Pectin kSdpcmFirstRead).
// Small control/event/ARP frames (<= 64 B) complete in a single CMD53.
inline constexpr uint32_t kSdpcmFirstRead = 64u;
inline constexpr uint32_t kSdpcmHdrLen = 12u;
inline constexpr uint32_t kF2BlockBytes = 512u;

// Adaptive RX worker drain parameters.
inline constexpr uint32_t kRxFramesPerWake = 64u;
inline constexpr uint32_t kMaxConsecutiveBursts = 4u;

// Fast-spin thresholds before falling back to udelay(1u) in SDHCI PIO waits
// (matches sdhci_bcm2712.cpp proven BCM2712 polling strategy).
inline constexpr uint32_t kCmdSpinIters = 512u;
inline constexpr uint32_t kBlkReadySpinIters = 2048u;

// Compute the SDPCM RX tail read length after reading `first_read` bytes.
// When the remaining bytes exceed one F2 block and rounding up to a whole
// block multiple fits inside `buf_capacity`, round up so the tail transfers
// as a single block-mode CMD53 (eliminating the trailing byte-mode CMD53).
constexpr uint32_t sdpcm_rx_tail_bytes(uint32_t frame_len, uint32_t first_read, uint32_t block_size,
                                       uint32_t buf_capacity) noexcept {
    if (frame_len <= first_read || block_size == 0u || first_read > buf_capacity) return 0u;
    const uint32_t rem = frame_len - first_read;
    const uint32_t avail = buf_capacity - first_read;
    const uint32_t aligned4 = (rem + 3u) & ~3u;
    if (rem > block_size) {
        const uint32_t padded = (rem + block_size - 1u) & ~(block_size - 1u);
        if (padded <= avail) return padded;
    }
    return (aligned4 <= avail) ? aligned4 : avail;
}

// Compute the SDPCM TX transfer length: 4-byte aligned up to one F2 block,
// and block-size aligned above one block so each frame uses a single CMD53.
constexpr uint32_t sdpcm_tx_xfer_len(uint32_t raw_len, uint32_t block_size) noexcept {
    if (raw_len == 0u || block_size == 0u) return 0u;
    uint32_t xfer = (raw_len + 3u) & ~3u;
    if (xfer > block_size) {
        xfer = (xfer + block_size - 1u) & ~(block_size - 1u);
    }
    return xfer;
}

// Count how many CMD53 transactions sdio::cmd53_xfer() emits for `len` bytes
// with function block size `block_size`.
constexpr uint32_t cmd53_segment_count(uint32_t len, uint16_t block_size) noexcept {
    if (len == 0u) return 0u;
    const uint32_t bsz = block_size ? static_cast<uint32_t>(block_size) : 64u;
    uint32_t rem = len;
    uint32_t segs = 0u;
    while (rem >= bsz) {
        uint32_t nblks = rem / bsz;
        if (nblks > 511u) nblks = 511u;
        rem -= nblks * bsz;
        ++segs;
    }
    while (rem > 0u) {
        const uint32_t chunk = (rem > 512u) ? 512u : rem;
        rem -= chunk;
        ++segs;
    }
    return segs;
}

// Adaptive sleep duration (ms) for wifi_rx_worker after draining `frames_drained`
// frames out of a `frames_cap` batch on burst index `consecutive_bursts`.
constexpr uint32_t rx_worker_sleep_ms(bool active_link_or_scan, uint32_t frames_drained, uint32_t frames_cap,
                                      uint32_t consecutive_bursts) noexcept {
    if (!active_link_or_scan) return 25u;
    if (frames_cap > 0u && frames_drained >= frames_cap && consecutive_bursts < kMaxConsecutiveBursts) {
        return 0u;
    }
    return (frames_drained > 0u) ? 1u : 2u;
}

// Compute which backplane window registers (lo/mid/hi) must be written when
// moving from `cur_win` to `new_win`.
struct BpWindowDiff {
    uint8_t lo;
    uint8_t mid;
    uint8_t hi;
    bool write_lo;
    bool write_mid;
    bool write_hi;
};

constexpr BpWindowDiff compute_bp_window_diff(bool valid, uint32_t cur_win, uint32_t new_win) noexcept {
    const uint8_t new_lo = static_cast<uint8_t>((new_win >> 8) & 0x80u);
    const uint8_t new_mid = static_cast<uint8_t>((new_win >> 16) & 0xFFu);
    const uint8_t new_hi = static_cast<uint8_t>((new_win >> 24) & 0xFFu);
    if (!valid) {
        return {new_lo, new_mid, new_hi, true, true, true};
    }
    const uint8_t old_lo = static_cast<uint8_t>((cur_win >> 8) & 0x80u);
    const uint8_t old_mid = static_cast<uint8_t>((cur_win >> 16) & 0xFFu);
    const uint8_t old_hi = static_cast<uint8_t>((cur_win >> 24) & 0xFFu);
    return {new_lo, new_mid, new_hi, new_lo != old_lo, new_mid != old_mid, new_hi != old_hi};
}

// Freestanding 8-byte word copy without emitting libc memcpy calls.
inline void fast_copy(void *dst, const void *src, size_t len) noexcept {
    auto *d = static_cast<uint8_t *>(dst);
    const auto *s = static_cast<const uint8_t *>(src);
    size_t i = 0u;
    while (i + 8u <= len) {
        uint64_t v = 0u;
        __builtin_memcpy(&v, s + i, 8u);
        __builtin_memcpy(d + i, &v, 8u);
        i += 8u;
    }
    while (i < len) {
        d[i] = s[i];
        ++i;
    }
}

// Stream one SDHCI PIO block from the 32-bit DATA_PORT register without
// per-word DMB/DSB barriers or per-byte inner loops.
inline void pio_read_block(const volatile uint32_t *data_port, uint8_t *dst, uint32_t blk_sz) noexcept {
    const uint32_t full_words = blk_sz / 4u;
    for (uint32_t w = 0u; w < full_words; ++w) {
        const uint32_t word = *data_port;
        __builtin_memcpy(dst, &word, 4u);
        dst += 4u;
    }
    const uint32_t tail = blk_sz & 3u;
    if (tail != 0u) {
        const uint32_t word = *data_port;
        for (uint32_t k = 0u; k < tail; ++k) {
            dst[k] = static_cast<uint8_t>((word >> (8u * k)) & 0xFFu);
        }
    }
}

// Stream one SDHCI PIO block to the 32-bit DATA_PORT register without
// per-word DMB/DSB barriers or per-byte inner loops.
inline void pio_write_block(volatile uint32_t *data_port, const uint8_t *src, uint32_t blk_sz) noexcept {
    const uint32_t full_words = blk_sz / 4u;
    for (uint32_t w = 0u; w < full_words; ++w) {
        uint32_t word = 0u;
        __builtin_memcpy(&word, src, 4u);
        *data_port = word;
        src += 4u;
    }
    const uint32_t tail = blk_sz & 3u;
    if (tail != 0u) {
        uint32_t word = 0u;
        for (uint32_t k = 0u; k < tail; ++k) {
            word |= static_cast<uint32_t>(src[k]) << (8u * k);
        }
        *data_port = word;
    }
}

} // namespace malum::wifi_perf
