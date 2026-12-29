// SPDX-License-Identifier: MIT
#pragma once
#include "g610_stream.hpp"
#include "g610_tables.hpp"

namespace malum::g610 {
// Use the gap between the AS0 queue pages and suspend buffers. Only the
// ring and fence page are reachable through this private address space.
constexpr unsigned test_offset = queue_offset + queue_count * queue_bytes;
static_assert(test_offset + 6 * 4096 <= suspend_offset);
inline bool test_maps(Tables &tables, uint64_t pa) noexcept {
    return tables.map(kGpuCs0RingVa, pa, 4096, false, false, true) &&
           tables.map(kGpuSyncVa, pa + 4096, 4096, true, false, true);
}
constexpr uint64_t test_words[] = {cs_move48(0, kGpuSyncVa + 64),
                                   cs_move32(2, 0x610),
                                   cs_move32(3, 0x3588),
                                   cs_sync_add64(0, 0, 2, 0, 0, true),
                                   cs_wait(1),
                                   cs_move48(0, kGpuSyncVa + 128),
                                   cs_move32(2, 0xabcdef01),
                                   cs_move32(3, 0x12345678),
                                   cs_sync_add64(0, 0, 2, 0, 0, true)};
inline bool test_values(const volatile uint64_t *p) noexcept {
    return p[8] == 0x358800000610ULL && !p[9] && p[16] == 0x12345678abcdef01ULL && !p[17];
}
} // namespace malum::g610
