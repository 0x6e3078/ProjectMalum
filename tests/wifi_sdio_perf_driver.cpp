#include "wifi_sdio_perf.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace ravyn::wifi_perf;

namespace {

void test_sdpcm_rx_tail_and_segments() {
    constexpr uint32_t kBufCap = kSdpcmFirstRead + 4096u + kF2BlockBytes;

    // Frames <= 64 B finish in the initial 64-byte CMD53 (0 tail bytes, 1 CMD53 total).
    assert(sdpcm_rx_tail_bytes(12u, kSdpcmFirstRead, kF2BlockBytes, kBufCap) == 0u);
    assert(sdpcm_rx_tail_bytes(48u, kSdpcmFirstRead, kF2BlockBytes, kBufCap) == 0u);
    assert(sdpcm_rx_tail_bytes(64u, kSdpcmFirstRead, kF2BlockBytes, kBufCap) == 0u);
    assert(cmd53_segment_count(kSdpcmFirstRead, kF2BlockBytes) == 1u);

    // Small tails (<= 512 B) round to 4-byte alignment -> 1 byte-mode (or 1-block) CMD53.
    assert(sdpcm_rx_tail_bytes(65u, kSdpcmFirstRead, kF2BlockBytes, kBufCap) == 4u);
    assert(sdpcm_rx_tail_bytes(70u, kSdpcmFirstRead, kF2BlockBytes, kBufCap) == 8u);
    assert(sdpcm_rx_tail_bytes(100u, kSdpcmFirstRead, kF2BlockBytes, kBufCap) == 36u);
    assert(sdpcm_rx_tail_bytes(576u, kSdpcmFirstRead, kF2BlockBytes, kBufCap) == 512u);
    assert(cmd53_segment_count(36u, kF2BlockBytes) == 1u);
    assert(cmd53_segment_count(512u, kF2BlockBytes) == 1u);

    // 1500-byte Ethernet frame (12 SDPCM + 4 BCDC + 1500 Eth = 1516 B):
    // Old path: 12 B hdr (1 CMD53) + 1504 B payload (1024 B block + 480 B byte = 2 CMD53s) = 3 CMD53s.
    assert(cmd53_segment_count(12u, kF2BlockBytes) + cmd53_segment_count(1504u, kF2BlockBytes) == 3u);
    // New path: 64 B first read (1 CMD53) + 1536 B block-rounded tail (3x512 B = 1 CMD53) = 2 CMD53s.
    const uint32_t eth_tail = sdpcm_rx_tail_bytes(1516u, kSdpcmFirstRead, kF2BlockBytes, kBufCap);
    assert(eth_tail == 1536u);
    assert(cmd53_segment_count(kSdpcmFirstRead, kF2BlockBytes) + cmd53_segment_count(eth_tail, kF2BlockBytes) ==
           2u);

    // Max 4096-byte escan frame: 4096 - 64 = 4032 -> rounded to 4096 (8 blocks, 1 CMD53).
    const uint32_t escan_tail = sdpcm_rx_tail_bytes(4096u, kSdpcmFirstRead, kF2BlockBytes, kBufCap);
    assert(escan_tail == 4096u);
    assert(kSdpcmFirstRead + escan_tail <= kBufCap);
    assert(cmd53_segment_count(escan_tail, kF2BlockBytes) == 1u);

    // Tight buffer capacity falls back to 4-byte aligned when block-padding would overflow.
    assert(sdpcm_rx_tail_bytes(1516u, kSdpcmFirstRead, kF2BlockBytes, 1520u) == 1452u);
    // Invalid / degenerate inputs.
    assert(sdpcm_rx_tail_bytes(100u, kSdpcmFirstRead, 0u, kBufCap) == 0u);
    assert(sdpcm_rx_tail_bytes(100u, 200u, kF2BlockBytes, 100u) == 0u);
    // Multi-chunk > 511 blocks splits cleanly.
    assert(cmd53_segment_count(512u * 512u, kF2BlockBytes) == 2u);
}

void test_sdpcm_tx_xfer_len() {
    assert(sdpcm_tx_xfer_len(0u, kF2BlockBytes) == 0u);
    assert(sdpcm_tx_xfer_len(16u, 0u) == 0u);
    assert(sdpcm_tx_xfer_len(16u, kF2BlockBytes) == 16u);
    assert(sdpcm_tx_xfer_len(70u, kF2BlockBytes) == 72u);
    assert(sdpcm_tx_xfer_len(512u, kF2BlockBytes) == 512u);
    assert(sdpcm_tx_xfer_len(513u, kF2BlockBytes) == 1024u);
    assert(sdpcm_tx_xfer_len(1516u, kF2BlockBytes) == 1536u);
    assert(sdpcm_tx_xfer_len(1536u, kF2BlockBytes) == 1536u);
    assert(cmd53_segment_count(sdpcm_tx_xfer_len(1516u, kF2BlockBytes), kF2BlockBytes) == 1u);
}

void test_rx_worker_sleep_policy() {
    // Inactive link/scan always sleeps 25 ms.
    assert(rx_worker_sleep_ms(false, 0u, kRxFramesPerWake, 0u) == 25u);
    assert(rx_worker_sleep_ms(false, kRxFramesPerWake, kRxFramesPerWake, 0u) == 25u);

    // Cap hit drains immediately (0 ms) up to kMaxConsecutiveBursts.
    for (uint32_t b = 0u; b < kMaxConsecutiveBursts; ++b) {
        assert(rx_worker_sleep_ms(true, kRxFramesPerWake, kRxFramesPerWake, b) == 0u);
    }
    // At consecutive burst cap, yield 1 ms to prevent starving other threads.
    assert(rx_worker_sleep_ms(true, kRxFramesPerWake, kRxFramesPerWake, kMaxConsecutiveBursts) == 1u);

    // Partial drain (active traffic) uses 1 ms; empty FIFO uses 2 ms.
    assert(rx_worker_sleep_ms(true, 1u, kRxFramesPerWake, 0u) == 1u);
    assert(rx_worker_sleep_ms(true, kRxFramesPerWake - 1u, kRxFramesPerWake, 0u) == 1u);
    assert(rx_worker_sleep_ms(true, 0u, kRxFramesPerWake, 0u) == 2u);
}

void test_bp_window_diff() {
    // First write (invalid cache) writes all 3 bytes.
    const auto d0 = compute_bp_window_diff(false, 0u, 0x18008000u);
    assert(d0.write_lo && d0.write_mid && d0.write_hi);
    assert(d0.lo == 0x80u && d0.mid == 0x00u && d0.hi == 0x18u);

    // Identical window writes nothing.
    const auto d1 = compute_bp_window_diff(true, 0x18008000u, 0x18008000u);
    assert(!d1.write_lo && !d1.write_mid && !d1.write_hi);

    // Adjacent 32 KiB window flips only lo (bit 15).
    const auto d2 = compute_bp_window_diff(true, 0x18008000u, 0x18000000u);
    assert(d2.write_lo && !d2.write_mid && !d2.write_hi);
    assert(d2.lo == 0x00u);

    // Different mid within same 16 MiB bank skips hi.
    const auto d3 = compute_bp_window_diff(true, 0x18000000u, 0x18020000u);
    assert(!d3.write_lo && d3.write_mid && !d3.write_hi);
    assert(d3.mid == 0x02u);

    // Jump to RAM @ 0x00198000 updates all three.
    const auto d4 = compute_bp_window_diff(true, 0x18020000u, 0x00198000u);
    assert(d4.write_lo && d4.write_mid && d4.write_hi);
    assert(d4.lo == 0x80u && d4.mid == 0x19u && d4.hi == 0x00u);
}

void test_fast_copy() {
    const size_t lengths[] = {0u, 1u, 2u, 3u, 4u, 7u, 8u, 9u, 15u, 16u, 63u, 64u, 1500u, 1516u};
    uint8_t src_buf[1600];
    uint8_t dst_buf[1600];
    for (size_t i = 0u; i < sizeof(src_buf); ++i) {
        src_buf[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xFFu);
    }

    for (size_t len : lengths) {
        for (size_t s_off : {0u, 1u, 3u, 5u}) {
            for (size_t d_off : {0u, 1u, 2u, 7u}) {
                std::memset(dst_buf, 0xA5, sizeof(dst_buf));
                fast_copy(dst_buf + d_off, src_buf + s_off, len);
                for (size_t i = 0u; i < d_off; ++i)
                    assert(dst_buf[i] == 0xA5u);
                for (size_t i = 0u; i < len; ++i)
                    assert(dst_buf[d_off + i] == src_buf[s_off + i]);
                for (size_t i = d_off + len; i < d_off + len + 16u; ++i)
                    assert(dst_buf[i] == 0xA5u);
            }
        }
    }
}

void test_pio_block_streaming() {
    const uint32_t lengths[] = {1u, 2u, 3u, 4u, 5u, 7u, 12u, 63u, 64u, 512u, 513u, 515u};
    uint8_t src[600];
    uint8_t dst[600];
    for (size_t i = 0u; i < sizeof(src); ++i) {
        src[i] = static_cast<uint8_t>((i * 41u + 7u) & 0xFFu);
    }

    for (uint32_t len : lengths) {
        // Test word-by-word read/write fidelity on a single 32-bit DATA_PORT register
        // by verifying 4-byte aligned chunks and tail packing/unpacking.
        for (uint32_t off : {0u, 1u, 3u}) {
            const uint32_t words = (len + 3u) / 4u;
            for (uint32_t w = 0u; w < words; ++w) {
                volatile uint32_t port = 0u;
                const uint32_t rem = len - w * 4u;
                const uint32_t chunk = (rem >= 4u) ? 4u : rem;
                pio_write_block(&port, src + off + w * 4u, chunk);

                std::memset(dst, 0x5Au, sizeof(dst));
                pio_read_block(&port, dst + off, chunk);
                for (uint32_t k = 0u; k < chunk; ++k) {
                    assert(dst[off + k] == src[off + w * 4u + k]);
                }
                assert(dst[off + chunk] == 0x5Au);
            }
        }

        // Test full multi-word streaming against a constant DATA_PORT pattern (0x12345678).
        volatile uint32_t rx_port = 0x12345678u;
        std::memset(dst, 0xCCu, sizeof(dst));
        pio_read_block(&rx_port, dst + 1u, len);
        assert(dst[0] == 0xCCu);
        for (uint32_t i = 0u; i < len; ++i) {
            const uint8_t expected = static_cast<uint8_t>((0x12345678u >> (8u * (i & 3u))) & 0xFFu);
            assert(dst[1u + i] == expected);
        }
        assert(dst[1u + len] == 0xCCu);
    }
}

} // namespace

int main() {
    test_sdpcm_rx_tail_and_segments();
    test_sdpcm_tx_xfer_len();
    test_rx_worker_sleep_policy();
    test_bp_window_diff();
    test_fast_copy();
    test_pio_block_streaming();
    std::printf("wifi_sdio_perf_driver: ALL PASSED\n");
    return 0;
}
