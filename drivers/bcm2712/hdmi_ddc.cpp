/* ---- BCM2712 HDMI DDC I2C (ported from Pectin, 60541f9, by Cosmo; used with permission) ---- */

#include "vc_mailbox.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace malum::mbox {

namespace {

/* Held for one transfer on the HDMI ports' control buses (EDID and SCDC). A transfer is a sequence of register
 * writes and a wait: a second one started in between ends both. Not held between tries. Taken last. */
IOLock *g_ddc_lock = nullptr;

inline constexpr uint64_t kBcm2712DdcPhys[2] = {0x107d508200ULL, 0x107d508280ULL};
inline constexpr uint32_t kBscRegChipAddr = 0x00u;
inline constexpr uint32_t kBscRegDataIn0 = 0x04u;
inline constexpr uint32_t kBscRegCnt = 0x24u;
inline constexpr uint32_t kBscRegCtl = 0x28u;
inline constexpr uint32_t kBscRegIicEn = 0x2cu;
inline constexpr uint32_t kBscRegDataOut0 = 0x30u;
inline constexpr uint32_t kBscRegCtlHi = 0x50u;

inline constexpr uint32_t kBscCtlDtfWr = 0x00u;
inline constexpr uint32_t kBscCtlDtfRd = 0x01u;
inline constexpr uint32_t kBscCtl93k = 0x80u;
inline constexpr uint32_t kBscCtlHiData4B = 0x40u;
inline constexpr uint32_t kBscIicEnable = 0x01u;
inline constexpr uint32_t kBscIicIntrp = 0x02u;
inline constexpr uint32_t kBscIicNoAck = 0x04u;
inline constexpr uint32_t kBscIicNoStop = 0x10u;
inline constexpr uint32_t kBscIicRestart = 0x40u;

MmioRegion g_ddc[2]{};

bool ddc_region(uint32_t port, MmioRegion &out) noexcept {
    if (port >= 2u) return false;
    platform::ScopedIoLock bus(g_ddc_lock);
    if (!g_ddc[port].valid() && !g_ddc[port].map(kBcm2712DdcPhys[port], 0x58u)) return false;
    out = g_ddc[port];
    return true;
}

bool bsc_wait_intrp(const MmioRegion &bsc, uint32_t *out_st) noexcept {
    const uint64_t t0 = now_usec();
    uint32_t st = 0u;
    while (now_usec() - t0 < 30000ULL) {
        st = bsc.rd32(kBscRegIicEn);
        if ((st & kBscIicIntrp) != 0u) break;
        udelay(20u);
    }
    if (out_st) *out_st = st;
    return (st & kBscIicIntrp) != 0u && (st & kBscIicNoAck) == 0u;
}

/* The bus clock the firmware chose, or 93 kHz. */
uint32_t bsc_clock_locked(const MmioRegion &bsc) noexcept {
    const uint32_t ctl = bsc.rd32(kBscRegCtl);
    return (ctl & 0x80u) ? (ctl & 0xB0u) : kBscCtl93k;
}

/* Reads at an offset in the whole EDID. Leaves the bus idle, whether it worked or not. */
bool bsc_ddc_read_32(const MmioRegion &bsc, uint32_t offset, uint8_t out[32], uint32_t *out_st) noexcept {
    platform::ScopedIoLock bus(g_ddc_lock);
    const uint32_t clk_bits = bsc_clock_locked(bsc);
    bsc.wr32(kBscRegIicEn, 0u);
    bsc.wr32(kBscRegCtlHi, kBscCtlHiData4B);

    /* A display has 256 bytes per segment, and goes back to segment 0 at every STOP. Restart alone still
     * lets a STOP out. The display keeps its offset across one, but not the segment. */
    const uint32_t segment = offset / 256u;
    const uint32_t hold = segment ? kBscIicRestart | kBscIicNoStop : kBscIicRestart;
    if (segment) {
        bsc.wr32(kBscRegChipAddr, 0x30u << 1);
        bsc.wr32(kBscRegDataIn0, segment);
        bsc.wr32(kBscRegCnt, 1u);
        bsc.wr32(kBscRegCtl, clk_bits | kBscCtlDtfWr);
        bsc.wr32(kBscRegIicEn, hold | kBscIicEnable);
        if (!bsc_wait_intrp(bsc, out_st)) {
            bsc.wr32(kBscRegIicEn, 0u);
            return false;
        }
        bsc.wr32(kBscRegIicEn, hold);
    }

    bsc.wr32(kBscRegChipAddr, 0x50u << 1);
    bsc.wr32(kBscRegDataIn0, offset % 256u);
    bsc.wr32(kBscRegCnt, 1u);
    bsc.wr32(kBscRegCtl, clk_bits | kBscCtlDtfWr);
    bsc.wr32(kBscRegIicEn, hold | kBscIicEnable);
    if (!bsc_wait_intrp(bsc, out_st)) {
        bsc.wr32(kBscRegIicEn, 0u);
        return false;
    }
    bsc.wr32(kBscRegIicEn, hold);

    bsc.wr32(kBscRegChipAddr, (0x50u << 1) | 1u);
    bsc.wr32(kBscRegCnt, 32u);
    bsc.wr32(kBscRegCtl, clk_bits | kBscCtlDtfRd);
    bsc.wr32(kBscRegIicEn, kBscIicEnable);
    if (!bsc_wait_intrp(bsc, out_st)) {
        bsc.wr32(kBscRegIicEn, 0u);
        return false;
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint32_t w = bsc.rd32(kBscRegDataOut0 + i * 4u);
        out[i * 4u + 0u] = static_cast<uint8_t>(w & 0xFFu);
        out[i * 4u + 1u] = static_cast<uint8_t>((w >> 8) & 0xFFu);
        out[i * 4u + 2u] = static_cast<uint8_t>((w >> 16) & 0xFFu);
        out[i * 4u + 3u] = static_cast<uint8_t>((w >> 24) & 0xFFu);
    }
    bsc.wr32(kBscRegIicEn, 0u);
    return true;
}

bool bsc_ddc_read_block(const MmioRegion &bsc, uint32_t base_off, uint8_t block[128],
                        uint32_t *out_st) noexcept {
    for (uint32_t off = 0u; off < 128u; off += 32u) {
        if (!bsc_ddc_read_32(bsc, base_off + off, block + off, out_st)) {
            return false;
        }
    }
    return true;
}

/* Reads the blocks after the first two, as far as they are good. Returns the length of the whole. */
[[gnu::cold]] uint32_t read_more_blocks(const MmioRegion &bsc, uint32_t port, uint8_t *edid) noexcept {
    const uint32_t count = ::edid::block_count(edid, edid + 128u);
    for (uint32_t n = 2u; n < count; ++n) {
        uint8_t *const block = edid + n * 128u;
        uint32_t st = 0u;
        bool ok = false;
        /* Type 0 is the first block again, from a display that ignored the segment. */
        for (uint32_t attempt = 0u; !ok && attempt < 2u; ++attempt)
            ok = bsc_ddc_read_block(bsc, n * 128u, block, &st) && block[0] && edid_sum_ok(block);
        klog("[malum:disp] DDC%u EDID block %u: %s type 0x%x st=0x%x\n", port, n, ok ? "ok" : "unreadable",
             ok ? block[0] : 0u, st);
        if (!ok) {
            mem_zero(block, 128u);
            return n * 128u;
        }
    }
    return (count > 2u ? count : 2u) * 128u;
}

bool read_ddc_edid_mask(uint32_t port_mask, uint8_t out_edid[kEdidMaxBytes], uint32_t *out_len,
                        uint32_t *out_port, uint32_t *out_attempts) noexcept {
    if (!out_edid || !out_len) return false;
    *out_len = 0u;
    if (out_attempts) *out_attempts = 0u;
    mem_zero(out_edid, kEdidMaxBytes);

    constexpr uint32_t kDdcMaxAttempts = 3u;
    constexpr uint32_t kDdcRetryDelayMs = 150u;
    constexpr uint64_t kDdcTotalBudgetUs = 500000ULL;

    MmioRegion bsc[2]{};
    bool any_mapped = false;
    for (uint32_t port = 0u; port < 2u; ++port) {
        if ((port_mask & (1u << port)) != 0u && ddc_region(port, bsc[port])) any_mapped = true;
    }
    if (!any_mapped) return false;

    const uint64_t start_us = now_usec();
    for (uint32_t attempt = 1u; attempt <= kDdcMaxAttempts; ++attempt) {
        if (out_attempts) *out_attempts = attempt;
        for (uint32_t port = 0u; port < 2u; ++port) {
            if (!bsc[port].valid()) continue;
            uint32_t last_st = 0u;
            const bool rd_ok = bsc_ddc_read_block(bsc[port], 0u, out_edid, &last_st);
            if (!rd_ok || !edid_header_ok(out_edid)) {
                mem_zero(out_edid, 128u);
                continue;
            }
            uint32_t len = 128u;
            if (out_edid[126] >= 1u) {
                for (uint32_t ext_try = 0u; ext_try < 2u; ++ext_try) {
                    uint32_t st1 = 0u;
                    if (bsc_ddc_read_block(bsc[port], 128u, out_edid + 128u, &st1) &&
                        edid_sum_ok(out_edid + 128u)) {
                        len = read_more_blocks(bsc[port], port, out_edid);
                        break;
                    }
                    mem_zero(out_edid + 128u, 128u);
                    if (ext_try == 0u) kpi_IOSleep(10u);
                }
            }
            *out_len = len;
            if (out_port) *out_port = port;
            return true;
        }
        if (attempt < kDdcMaxAttempts) {
            const uint64_t elapsed_us = now_usec() - start_us;
            if (elapsed_us >= kDdcTotalBudgetUs) break;
            const uint32_t rem_ms = static_cast<uint32_t>((kDdcTotalBudgetUs - elapsed_us) / 1000ULL);
            if (rem_ms < 20u) break;
            kpi_IOSleep((rem_ms < kDdcRetryDelayMs) ? rem_ms : kDdcRetryDelayMs);
        }
    }
    return false;
}

} // namespace

bool ddc_init() noexcept {
    if (!g_ddc_lock) g_ddc_lock = kpi_IOLockAlloc();
    return g_ddc_lock != nullptr;
}

DdcProbe probe_ddc(uint32_t port, uint8_t out_head[32], uint32_t *out_st) noexcept {
    if (out_st) *out_st = 0u;
    if (!out_head) return DdcProbe::kUnavailable;
    mem_zero(out_head, 32u);
    MmioRegion bsc{};
    if (!ddc_region(port, bsc)) return DdcProbe::kUnavailable;
    if (!bsc_ddc_read_32(bsc, 0u, out_head, out_st)) return DdcProbe::kNoAnswer;
    static constexpr uint8_t kHeader[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (out_head[i] != kHeader[i]) return DdcProbe::kNotEdid;
    }
    return DdcProbe::kEdid;
}

bool read_ddc_edid(uint8_t out_edid[kEdidMaxBytes], uint32_t *out_len, uint32_t *out_port,
                   uint32_t *out_attempts) noexcept {
    return read_ddc_edid_mask(3u, out_edid, out_len, out_port, out_attempts);
}

bool read_ddc_edid_on_port(uint32_t port, uint8_t out_edid[kEdidMaxBytes], uint32_t *out_len,
                           uint32_t *out_attempts) noexcept {
    if (port >= 2u) return false;
    return read_ddc_edid_mask(1u << port, out_edid, out_len, nullptr, out_attempts);
}

bool scdc_write(uint32_t port, uint8_t reg, uint8_t val) noexcept {
    MmioRegion bsc{};
    if (!ddc_region(port, bsc)) return false;
    platform::ScopedIoLock bus(g_ddc_lock);
    const uint32_t clk_bits = bsc_clock_locked(bsc);
    bsc.wr32(kBscRegIicEn, 0u);
    bsc.wr32(kBscRegCtlHi, kBscCtlHiData4B);
    bsc.wr32(kBscRegChipAddr, 0x54u << 1);
    bsc.wr32(kBscRegDataIn0, static_cast<uint32_t>(reg) | (static_cast<uint32_t>(val) << 8));
    bsc.wr32(kBscRegCnt, 2u);
    bsc.wr32(kBscRegCtl, clk_bits | kBscCtlDtfWr);
    bsc.wr32(kBscRegIicEn, kBscIicEnable);
    uint32_t st = 0u;
    const bool ok = bsc_wait_intrp(bsc, &st);
    bsc.wr32(kBscRegIicEn, 0u);
    return ok;
}

} // namespace malum::mbox
