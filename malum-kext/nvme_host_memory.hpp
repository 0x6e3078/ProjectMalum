#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, PR #9 by Jeff Geerling) by Cosmo; used with permission.
 *
 * NVMe Host Memory Buffer sizing (NVMe 1.4, Set Features 0Dh).
 *
 * DRAM-less controllers keep part of their mapping tables in host memory. Identify Controller
 * reports how much they want (HMPRE, bytes 275:272), the least they can use (HMMIN, 279:276),
 * the smallest descriptor they accept (HMMINDS, 335:332) and the most descriptors they accept
 * (HMMAXD, 337:336). All sizes are in 4 KiB units, the memory page size this driver programs
 * into CC.MPS. Pure constexpr so tests/nvme_host_memory_driver.cpp can check it on the host.
 */

#include <stdint.h>

namespace malum::nvme::hmb {

inline constexpr uint64_t kPageSize = 4096u;

struct Entry {
    uint64_t address; /* BADD: page aligned bus address */
    uint32_t pages;   /* BSIZE: contiguous memory pages */
    uint32_t reserved;
};
static_assert(sizeof(Entry) == 16u, "HMB descriptor entry must be 16 bytes");

/* One controller page holds the whole descriptor list. */
inline constexpr uint32_t kMaxEntries = static_cast<uint32_t>(kPageSize / sizeof(Entry));

inline constexpr uint32_t kFeatureId = 0x0Du;
inline constexpr uint32_t kEnable = 1u; /* EHM */
inline constexpr uint32_t kReturn = 2u; /* MR: same buffer and contents as before the reset */

/* Conservative 64 MiB default HMB cap across all drives (NVMe 1.4 FACT-01/02).
 * Chunks up to 4 MiB (up to 256 MiB fits in 64 descriptors). */
inline constexpr uint64_t kDefaultCapBytes = uint64_t{64} << 20;
inline constexpr uint64_t kMaxChunkBytes = uint64_t{4} << 20;

struct Plan {
    uint64_t target;   /* bytes to offer (exact multiple of smallest), 0 = do not enable */
    uint64_t minimum;  /* smallest total the controller accepts */
    uint64_t largest;  /* first chunk size to try (exact multiple of smallest) */
    uint64_t smallest; /* last chunk size to try (max(HMMINDS, 2) * 4 KiB) */
    uint32_t entries;  /* descriptor limit */
};

constexpr uint64_t round_down_pages(uint64_t bytes) noexcept {
    return bytes & ~(kPageSize - 1u);
}

constexpr uint64_t round_down_multiple(uint64_t bytes, uint64_t unit) noexcept {
    return unit != 0u ? (bytes / unit) * unit : 0ULL;
}

constexpr Plan plan(uint32_t preferred_pages, uint32_t minimum_pages, uint32_t descriptor_pages,
                    uint16_t descriptors, uint64_t cap) noexcept {
    Plan p{};
    const uint64_t preferred = uint64_t(preferred_pages) * kPageSize;
    p.minimum = uint64_t(minimum_pages) * kPageSize;
    const uint64_t raw_target = round_down_pages(preferred < cap ? preferred : cap);
    if (!raw_target) return {};
    /* HMMINDS bounds every descriptor. Like Linux, never go below two pages.
     * Round target down to an exact multiple of floor so the final remainder chunk never violates
     * HMMINDS alignment on strict controllers (e.g. Phison E21T / SMI). */
    const uint64_t floor = uint64_t(descriptor_pages > 2u ? descriptor_pages : 2u) * kPageSize;
    p.target = round_down_multiple(raw_target, floor);
    if (!p.target || p.minimum > p.target || floor > p.target) return {};
    p.entries = descriptors && descriptors < kMaxEntries ? descriptors : kMaxEntries;
    uint64_t largest = kMaxChunkBytes;
    while (largest / 2u >= p.target && largest / 2u >= floor)
        largest /= 2u;
    largest = round_down_multiple(largest, floor);
    p.largest = largest > floor ? largest : floor;
    p.smallest = floor;
    return p;
}

/* A partial allocation is usable when it meets HMMIN. */
constexpr bool usable(uint64_t bytes, const Plan &p) noexcept {
    return bytes && bytes >= p.minimum;
}

} // namespace malum::nvme::hmb
