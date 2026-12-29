// SPDX-License-Identifier: MIT
#pragma once
/* What an SD card says about a transfer in its R1 answers: the card status, SD Physical Layer Simplified
 * Specification 6.00, section 4.10.1, table 4-42. The controller only checks the bus, so a write to a protected
 * block or a failed cell shows up here and nowhere else. */

#include <stdint.h>

namespace malum::sdhci::card {

/* Every error bit about the card's own work (type E, cleared by reading it), so each answer counts. */
inline constexpr uint32_t kOutOfRange = 1u << 31;
inline constexpr uint32_t kErrors = 0xFD398008u;

/* Command CRC error and illegal command. They are about the command before the one that was answered. */
inline constexpr uint32_t kPreviousCommand = (1u << 23) | (1u << 22);

/* Transfer state and READY_FOR_DATA: nothing is being programmed any more. */
inline constexpr bool is_ready(uint32_t status) noexcept {
    return (status & 0x1F00u) == ((4u << 9) | (1u << 8));
}

/* Programming, or not ready for data. Not a card that still sends or receives: that one needs a stop. */
inline constexpr bool is_busy(uint32_t status) noexcept {
    const uint32_t state = (status >> 9) & 0xFu;
    return state == 7u || (state == 4u && (status & (1u << 8)) == 0u);
}

/* Section 4.3.3: a CMD18 that reads the last block may set OUT_OF_RANGE although nothing is wrong. */
inline constexpr uint32_t ignored(bool is_read, uint64_t lba, uint32_t count, uint64_t block_count) noexcept {
    return is_read && count > 1u && lba + count == block_count ? kOutOfRange : 0u;
}

} // namespace malum::sdhci::card
