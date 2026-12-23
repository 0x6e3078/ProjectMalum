#pragma once
/* Pure Radxa ROCK 5B (RK3588) ARM Mali-G610 LPAE Stage-1 MMU and CSF MCU firmware protocol.
 * Shared by rk3588_mali_fw.cpp and C++20 host unit tests.
 *
 * Register offsets, LPAE Stage-1 descriptors, CSF binary format, and global interface layouts
 * verified against upstream Linux v6.14 (GPL-2.0 or MIT):
 *   - drivers/gpu/drm/panthor/panthor_regs.h
 *   - drivers/gpu/drm/panthor/panthor_mmu.c
 *   - drivers/gpu/drm/panthor/panthor_fw.h & panthor_fw.c
 */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::rk3588_mali {

/* Dedicated Low-DRAM aperture for Mali-G610 CSF firmware and AS0 page tables (--mem-gb 12).
 * Sits cleanly above USB 32-bit pool [0x50000000..0x54000000) and VOP2 FB [0x54000000..0x55000000). */
inline constexpr uint64_t kMaliFwStagePhys = 0x55000000ULL;
inline constexpr uint32_t kMaliFwStageMaxBytes = 0x00080000u; /* 512 KiB (arch10.8 bin is 282,624 B) */
inline constexpr uint64_t kMaliFwMemPhys = 0x55080000ULL;
inline constexpr uint32_t kMaliFwMemBytes = 0x00180000u;      /* 1.5 MiB for mapped MCU sections */
inline constexpr uint64_t kMaliAs0PtPhys = 0x55200000ULL;
inline constexpr uint32_t kMaliAs0PtBytes = 0x00040000u;      /* 256 KiB (64 x 4 KiB LPAE tables) */
inline constexpr uint32_t kMaliPageSize = 4096u;

/* Job & MMU control registers + CSF doorbell 0 (panthor_regs.h). */
inline constexpr uint32_t kJobIntRawstat = 0x1000u;
inline constexpr uint32_t kJobIntStat = 0x100Cu;
inline constexpr uint32_t kJobIntGlobalIf = 1u << 31;

inline constexpr uint32_t kMmuIntRawstat = 0x2000u;
inline constexpr uint32_t kMmuIntStat = 0x200Cu;

inline constexpr uint32_t kMmuBase = 0x2400u;
inline constexpr uint32_t kMmuAsStride = 0x40u;

constexpr uint32_t mmu_as_reg(uint32_t as, uint32_t off) noexcept {
    return kMmuBase + as * kMmuAsStride + off;
}

inline constexpr uint32_t kAsTranstabLo = 0x00u;
inline constexpr uint32_t kAsTranstabHi = 0x04u;
inline constexpr uint32_t kAsMemattrLo = 0x08u;
inline constexpr uint32_t kAsMemattrHi = 0x0Cu;
inline constexpr uint32_t kAsLockaddrLo = 0x10u;
inline constexpr uint32_t kAsLockaddrHi = 0x14u;
inline constexpr uint32_t kAsCommand = 0x18u;
inline constexpr uint32_t kAsFaultstatus = 0x1Cu;
inline constexpr uint32_t kAsFaultaddrLo = 0x20u;
inline constexpr uint32_t kAsFaultaddrHi = 0x24u;
inline constexpr uint32_t kAsStatus = 0x28u;
inline constexpr uint32_t kAsTranscfgLo = 0x30u;
inline constexpr uint32_t kAsTranscfgHi = 0x34u;

inline constexpr uint32_t kAsCmdUpdate = 1u;
inline constexpr uint32_t kAsCmdLock = 2u;
inline constexpr uint32_t kAsCmdUnlock = 3u;
inline constexpr uint32_t kAsCmdFlushPt = 4u;
inline constexpr uint32_t kAsCmdFlushMem = 5u;
inline constexpr uint32_t kAsStatusActive = 1u << 0;

inline constexpr uint32_t kMcuCtrlDisable = 0u;
inline constexpr uint32_t kMcuCtrlEnable = 1u;
inline constexpr uint32_t kMcuCtrlAuto = 2u;

inline constexpr uint32_t kCsfDoorbell0Offset = 0x80000u;

/* Non-coherent RK3588 AArch64 4 KiB LPAE Stage-1 MMU settings (panthor_mmu.c:767,1944 + io-pgtable-arm.c).
 * MEMATTR index 0 = NC + SH_MIDGARD_INNER + no alloc (0x4C) for SHARED/UNCACHED MCU regions.
 * MEMATTR index 1 = WB + SH_MIDGARD_INNER + RW alloc (0x8F) for cached code/data regions. */
inline constexpr uint64_t kAsMemattrNonCoherent = 0x0000000000008F4CULL;

constexpr uint64_t make_as_transcfg_aarch64_4k(uint32_t va_bits, bool coherent) noexcept {
    const uint64_t ina = (va_bits <= 55u) ? static_cast<uint64_t>(55u - va_bits) : 0ULL;
    uint64_t cfg = (2ULL << 24) | /* PTW_MEMATTR_WB */
                   (1ULL << 30) | /* PTW_RA */
                   (6ULL << 0) |  /* ADRMODE_AARCH64_4K */
                   (ina << 6);    /* INA_BITS(55 - va_bits) */
    if (coherent) cfg |= (2ULL << 28); /* PTW_SH_OS */
    return cfg;
}

/* Lock entire 64-bit address space (panthor_mmu.c lock_region(0, ~0ULL) -> width 63 = 0x3F). */
inline constexpr uint64_t kAsLockFullSpace = 63ULL;

/* AArch64 4 KiB 4-level LPAE page-table helpers (VA 48-bit: L0[47:39], L1[38:30], L2[29:21], L3[20:12]). */
constexpr uint32_t lpae_level_index(uint64_t va, uint32_t level) noexcept {
    const uint32_t shift = 39u - level * 9u;
    return static_cast<uint32_t>((va >> shift) & 0x1FFULL);
}

constexpr uint64_t lpae_table_desc(uint64_t next_table_pa) noexcept {
    return (next_table_pa & 0x0000FFFFFFFFF000ULL) | 0x3ULL;
}

constexpr uint64_t lpae_page_desc(uint64_t pa, bool writable, bool executable, bool uncached) noexcept {
    uint64_t d = (pa & 0x0000FFFFFFFFF000ULL) | 0x3ULL; /* VALID | PAGE */
    d |= uncached ? (0ULL << 2) : (1ULL << 2);         /* AttrIndx: 0=NC, 1=WB (io-pgtable-arm.c) */
    d |= writable ? (1ULL << 6) : (3ULL << 6);         /* AP[2:1]: 01=RW, 11=RO */
    d |= uncached ? (2ULL << 8) : (3ULL << 8);         /* SH: 10=OS(NC), 11=IS(Midgard-inner) */
    d |= (1ULL << 10) | (1ULL << 11);                  /* AF=1 | nG=1 */
    if (!executable) {
        d |= (1ULL << 53) | (1ULL << 54);              /* PXN | UXN */
    }
    return d;
}

/* CSF firmware binary header & section entry constants (panthor_fw.c). */
inline constexpr uint32_t kCsfFwMagic = 0xC3F13A6Eu;
inline constexpr uint8_t kCsfFwMajorMax = 0u;
inline constexpr uint32_t kCsfMcuSharedVa = 0x04000000u;

inline constexpr uint32_t kCsfFwEntryIface = 0u;
inline constexpr uint32_t kCsfFwEntryConfig = 1u;
inline constexpr uint32_t kCsfFwEntryFutfTest = 2u;
inline constexpr uint32_t kCsfFwEntryTraceBuf = 3u;
inline constexpr uint32_t kCsfFwEntryTimelineMeta = 4u;
inline constexpr uint32_t kCsfFwEntryBuildInfo = 6u;
inline constexpr uint32_t kCsfFwEntryOptional = 1u << 31;

inline constexpr uint32_t kFwIfaceRd = 1u << 0;
inline constexpr uint32_t kFwIfaceWr = 1u << 1;
inline constexpr uint32_t kFwIfaceEx = 1u << 2;
inline constexpr uint32_t kFwIfaceCacheModeMask = 3u << 3;
inline constexpr uint32_t kFwIfaceCacheCached = 1u << 3;
inline constexpr uint32_t kFwIfaceProt = 1u << 5;
inline constexpr uint32_t kFwIfaceShared = 1u << 30;
inline constexpr uint32_t kFwIfaceZero = 1u << 31;
inline constexpr uint32_t kFwIfaceSupportedFlags =
    kFwIfaceRd | kFwIfaceWr | kFwIfaceEx | kFwIfaceCacheModeMask | kFwIfaceProt | kFwIfaceShared | kFwIfaceZero;

inline constexpr uint32_t kMaxFwSections = 16u;

struct CsfFwSectionDesc {
    uint32_t flags;
    uint32_t va_start;
    uint32_t va_end;
    uint32_t data_start;
    uint32_t data_end;
};

struct CsfFwParsed {
    uint8_t major;
    uint8_t minor;
    uint32_t version_hash;
    uint32_t header_size;
    uint32_t section_count;
    int32_t shared_index;
    CsfFwSectionDesc sections[kMaxFwSections];
};

constexpr uint32_t read_le32(const uint8_t *p, size_t off) noexcept {
    return static_cast<uint32_t>(p[off]) | (static_cast<uint32_t>(p[off + 1u]) << 8) |
           (static_cast<uint32_t>(p[off + 2u]) << 16) | (static_cast<uint32_t>(p[off + 3u]) << 24);
}

/* Strictly parse and validate a mali_csffw.bin image without touching hardware. */
inline bool parse_csf_fw_image(const uint8_t *blob, size_t blob_size, CsfFwParsed &out) noexcept {
    out = {};
    out.shared_index = -1;
    if (!blob || blob_size < 20u || blob_size > kMaliFwStageMaxBytes) return false;

    const uint32_t magic = read_le32(blob, 0u);
    const uint8_t minor = blob[4u];
    const uint8_t major = blob[5u];
    const uint32_t vhash = read_le32(blob, 8u);
    const uint32_t hdr_size = read_le32(blob, 16u);
    if (magic != kCsfFwMagic || major > kCsfFwMajorMax) return false;
    if (hdr_size < 20u || hdr_size > blob_size || (hdr_size & 3u) != 0u) return false;

    out.major = major;
    out.minor = minor;
    out.version_hash = vhash;
    out.header_size = hdr_size;

    size_t off = 20u;
    while (off < hdr_size) {
        if (off + 4u > hdr_size) return false;
        const uint32_t ehdr = read_le32(blob, off);
        const uint32_t etype = ehdr & 0xFFu;
        const uint32_t esize = (ehdr >> 8) & 0xFFu;
        if (esize < 4u || (esize & 3u) != 0u || off + esize > hdr_size) return false;

        if (etype == kCsfFwEntryIface) {
            if (esize < 24u) return false;
            const uint32_t flags = read_le32(blob, off + 4u);
            const uint32_t va_start = read_le32(blob, off + 8u);
            const uint32_t va_end = read_le32(blob, off + 12u);
            const uint32_t data_start = read_le32(blob, off + 16u);
            const uint32_t data_end = read_le32(blob, off + 20u);

            if ((flags & ~kFwIfaceSupportedFlags) != 0u) return false;
            if (va_end < va_start || data_end < data_start || data_end > blob_size) return false;
            if ((va_start & (kMaliPageSize - 1u)) != 0u || (va_end & (kMaliPageSize - 1u)) != 0u) return false;
            if ((data_end - data_start) > (va_end - va_start)) return false;

            if ((flags & kFwIfaceProt) == 0u) {
                if (va_start == kCsfMcuSharedVa && (flags & kFwIfaceShared) == 0u) return false;
                if (out.section_count >= kMaxFwSections) return false;
                if (va_start == kCsfMcuSharedVa) out.shared_index = static_cast<int32_t>(out.section_count);
                out.sections[out.section_count++] = {flags, va_start, va_end, data_start, data_end};
            }
        } else if (etype != kCsfFwEntryConfig && etype != kCsfFwEntryFutfTest &&
                   etype != kCsfFwEntryTraceBuf && etype != kCsfFwEntryTimelineMeta &&
                   etype != kCsfFwEntryBuildInfo) {
            if ((ehdr & kCsfFwEntryOptional) == 0u) return false;
        }
        off += esize;
    }

    return out.section_count > 0u && out.shared_index >= 0;
}

/* Global CSF interface structures in shared MCU memory @ VA 0x04000000 (panthor_fw.h).
 * Access with plain volatile 32-bit loads/stores + DSB (never atomic RMW on NC mappings). */
struct GlbControlIface {
    uint32_t version;
    uint32_t features;
    uint32_t input_va;
    uint32_t output_va;
    uint32_t group_num;
    uint32_t group_stride;
    uint32_t perfcnt_size;
    uint32_t instr_features;
};

struct GlbInputIface {
    uint32_t req;
    uint32_t ack_irq_mask;
    uint32_t doorbell_req;
    uint32_t reserved1;
    uint32_t progress_timer;
    uint32_t poweroff_timer;
    uint32_t core_en_mask_lo;
    uint32_t core_en_mask_hi;
    uint32_t reserved2;
    uint32_t perfcnt_as;
    uint32_t perfcnt_base_lo;
    uint32_t perfcnt_base_hi;
    uint32_t perfcnt_extract;
    uint32_t reserved3[3];
    uint32_t perfcnt_config;
    uint32_t perfcnt_csg_select;
    uint32_t perfcnt_fw_enable;
    uint32_t perfcnt_csg_enable;
    uint32_t perfcnt_csf_enable;
    uint32_t perfcnt_shader_enable;
    uint32_t perfcnt_tiler_enable;
    uint32_t perfcnt_mmu_l2_enable;
    uint32_t reserved4[8];
    uint32_t idle_timer;
};
static_assert(offsetof(GlbInputIface, idle_timer) == 0x80u);

struct GlbOutputIface {
    uint32_t ack;
    uint32_t reserved1;
    uint32_t doorbell_ack;
    uint32_t reserved2;
    uint32_t halt_status;
    uint32_t perfcnt_status;
    uint32_t perfcnt_insert;
};

inline constexpr uint32_t kGlbHalt = 1u << 0;
inline constexpr uint32_t kGlbCfgProgressTimer = 1u << 1;
inline constexpr uint32_t kGlbCfgAllocEn = 1u << 2;
inline constexpr uint32_t kGlbCfgPoweroffTimer = 1u << 3;
inline constexpr uint32_t kGlbPing = 1u << 8;
inline constexpr uint32_t kGlbIdleEn = 1u << 10;
inline constexpr uint32_t kGlbIdle = 1u << 26;

} // namespace ravyn::rk3588_mali
