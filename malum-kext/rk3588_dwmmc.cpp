/* Clean-room RK3588 Synopsys DesignWare dw_mmc (0xFE2C0000) microSD driver and
 * IOBlockStorageDevice service for Project Malum (macOS 27.2.1 on Radxa ROCK 5B).
 *
 * Uses FIFO PIO (32-bit or 64-bit selected dynamically from HCON.HDATA_WIDTH) with multi-block
 * CMD18/CMD25 + hardware Auto-CMD12 so it runs identically under both --mem-gb 3 and --mem-gb 12
 * without 32-bit DMA bounce overhead, while preserving U-Boot's verified SD clock and 3.3V rails.
 */

#include <stddef.h>
#include <stdint.h>

#include "partition_map.hpp"
#include "rk3588_dwmmc_proto.hpp"
#include "sd_cid.hpp"
#include "storage_props.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::rk3588_dwmmc {
namespace {

inline constexpr uint32_t kInstanceSize = 0x200u;
inline constexpr size_t kBounceBytes = static_cast<size_t>(kMaxChunkBlocks) * kBlockSize;

struct Controller {
    MmioRegion mmio;
    IOLock *lock;
    uint8_t *bounce;
    IOService *svc;

    uint64_t block_count;
    uint64_t capacity_bytes;
    uint32_t fifo_off;
    uint32_t fifo_depth;
    uint32_t fifo_width_bits;
    uint32_t saved_clkdiv;
    uint32_t active_clkdiv;
    uint32_t rca;
    bool sdhc;
    bool bus_4bit;
    bool high_speed;
    bool has_apfs;
    bool publish_deferred;
    bool online;
    sd::CardIdentity ident;
    uint32_t last_rint;
};

Controller g_ctl{};
CustomMetaClass g_meta{};
uint64_t *g_vptr = nullptr;

inline bool wait_reg_clear(uint32_t reg, uint32_t mask, uint32_t timeout_us) noexcept {
    const uint64_t deadline = now_usec() + timeout_us;
    for (;;) {
        if ((g_ctl.mmio.rd32(reg) & mask) == 0u) return true;
        if (now_usec() >= deadline) return false;
        udelay(5u);
    }
}

inline bool wait_not_busy(uint32_t timeout_us) noexcept {
    return wait_reg_clear(kRegStatus, kStatusDataBusy, timeout_us);
}

bool reset_ctrl(uint32_t bits) noexcept {
    const uint32_t v = (g_ctl.mmio.rd32(kRegCtrl) & ~(kCtrlIntEnable | kCtrlDmaEnable | kCtrlUseIdmac)) | bits;
    g_ctl.mmio.wr32(kRegCtrl, v);
    return wait_reg_clear(kRegCtrl, bits, 20000u);
}

bool update_clock() noexcept {
    for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
        g_ctl.mmio.wr32(kRegRintSts, kIntHle);
        g_ctl.mmio.wr32(kRegCmdArg, 0u);
        g_ctl.mmio.wr32(kRegCmd, kCmdStart | kCmdUpdClk | kCmdPrvDatWait);
        if (wait_reg_clear(kRegCmd, kCmdStart, 50000u)) {
            if ((g_ctl.mmio.rd32(kRegRintSts) & kIntHle) == 0u) return true;
        }
        udelay(100u);
    }
    return false;
}

bool set_clock_div(uint32_t div) noexcept {
    if (!wait_not_busy(200000u)) return false;
    g_ctl.mmio.wr32(kRegClkEna, 0u);
    if (!update_clock()) return false;
    g_ctl.mmio.wr32(kRegClkSrc, 0u);
    g_ctl.mmio.wr32(kRegClkDiv, div & 0xFFu);
    if (!update_clock()) return false;
    g_ctl.mmio.wr32(kRegClkEna, kClkEnable);
    if (!update_clock()) return false;
    g_ctl.active_clkdiv = div & 0xFFu;
    return true;
}

bool send_cmd(uint8_t idx, uint32_t arg, RespType resp, uint32_t *out_resp, bool init_seq = false) noexcept {
    if (idx != 0u && idx != 12u && idx != 13u) {
        if (!wait_not_busy(250000u)) return false;
    }
    g_ctl.mmio.wr32(kRegRintSts, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegCmdArg, arg);
    g_ctl.mmio.wr32(kRegCmd, encode_cmd(idx, resp, false, false, false, init_seq));

    if (!wait_reg_clear(kRegCmd, kCmdStart, 50000u)) {
        g_ctl.last_rint = g_ctl.mmio.rd32(kRegRintSts);
        return false;
    }
    const uint64_t deadline = now_usec() + 50000u;
    uint32_t rint = 0u;
    for (;;) {
        rint = g_ctl.mmio.rd32(kRegRintSts);
        if ((rint & (kIntCmdDone | kIntCmdErrMask)) != 0u) break;
        if (now_usec() >= deadline) {
            g_ctl.last_rint = rint;
            return false;
        }
        udelay(5u);
    }
    g_ctl.last_rint = rint;
    g_ctl.mmio.wr32(kRegRintSts, kIntCmdDone | kIntCmdErrMask);
    if ((rint & kIntCmdErrMask) != 0u) return false;

    if (out_resp) {
        if (resp == RespType::R2) {
            out_resp[0] = g_ctl.mmio.rd32(kRegResp0);
            out_resp[1] = g_ctl.mmio.rd32(kRegResp1);
            out_resp[2] = g_ctl.mmio.rd32(kRegResp2);
            out_resp[3] = g_ctl.mmio.rd32(kRegResp3);
        } else if (resp != RespType::None) {
            out_resp[0] = g_ctl.mmio.rd32(kRegResp0);
        }
    }
    if (resp == RespType::R1b) {
        if (!wait_not_busy(500000u)) return false;
    }
    return true;
}

bool send_app_cmd(uint8_t idx, uint32_t arg, RespType resp, uint32_t *out_resp) noexcept {
    uint32_t r55 = 0u;
    if (!send_cmd(55u, g_ctl.rca << 16, RespType::R1, &r55)) return false;
    return send_cmd(idx, arg, resp, out_resp);
}

inline void store_le32(uint8_t *dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v);
    dst[1] = static_cast<uint8_t>(v >> 8);
    dst[2] = static_cast<uint8_t>(v >> 16);
    dst[3] = static_cast<uint8_t>(v >> 24);
}

inline uint32_t load_le32(const uint8_t *src) noexcept {
    return static_cast<uint32_t>(src[0]) | (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) | (static_cast<uint32_t>(src[3]) << 24);
}

inline void store_le64(uint8_t *dst, uint64_t v) noexcept {
    store_le32(dst, static_cast<uint32_t>(v));
    store_le32(dst + 4, static_cast<uint32_t>(v >> 32));
}

inline uint64_t load_le64(const uint8_t *src) noexcept {
    return static_cast<uint64_t>(load_le32(src)) | (static_cast<uint64_t>(load_le32(src + 4)) << 32);
}

/* Execute a PIO data transfer (read or write) of `byte_count` bytes with block size `blk_size`.
 * Supports both 32-bit and 64-bit dw_mmc FIFO widths detected from HCON.HDATA_WIDTH. */
bool pio_data_cmd(uint8_t idx, uint32_t arg, bool is_write, bool auto_stop, uint32_t blk_size,
                  uint32_t byte_count, uint8_t *buf) noexcept {
    if (!buf || byte_count == 0u || blk_size == 0u || (byte_count % 8u) != 0u) return false;
    if (!wait_not_busy(500000u)) return false;
    if (!reset_ctrl(kCtrlFifoReset)) return false;

    g_ctl.mmio.wr32(kRegRintSts, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegBlkSiz, blk_size);
    g_ctl.mmio.wr32(kRegBytCnt, byte_count);
    g_ctl.mmio.wr32(kRegCmdArg, arg);
    g_ctl.mmio.wr32(kRegCmd, encode_cmd(idx, RespType::R1, true, is_write, auto_stop, false));

    if (!wait_reg_clear(kRegCmd, kCmdStart, 50000u)) {
        g_ctl.last_rint = g_ctl.mmio.rd32(kRegRintSts);
        return false;
    }

    const bool wide64 = (g_ctl.fifo_width_bits == 64u);
    const uint32_t entry_bytes = wide64 ? 8u : 4u;
    const uint32_t total_entries = byte_count / entry_bytes;
    uint32_t done = 0u;
    auto *fifo32 = reinterpret_cast<volatile uint32_t *>(g_ctl.mmio.raw() + g_ctl.fifo_off);
    auto *fifo64 = reinterpret_cast<volatile uint64_t *>(g_ctl.mmio.raw() + g_ctl.fifo_off);

    const uint64_t deadline = now_usec() + 2000000ULL;
    bool cmd_checked = false;
    while (done < total_entries) {
        const uint32_t rint = g_ctl.mmio.rd32(kRegRintSts);
        if (!cmd_checked && (rint & (kIntCmdDone | kIntCmdErrMask)) != 0u) {
            cmd_checked = true;
            if ((rint & kIntCmdErrMask) != 0u) {
                g_ctl.last_rint = rint;
                return false;
            }
        }
        if ((rint & kIntDataErrMask) != 0u) {
            g_ctl.last_rint = rint;
            return false;
        }
        const uint32_t count = fifo_count(g_ctl.mmio.rd32(kRegStatus));
        if (!is_write) {
            uint32_t avail = count;
            if (avail > total_entries - done) avail = total_entries - done;
            if (avail > 0u) {
                for (uint32_t i = 0u; i < avail; ++i) {
                    if (wide64)
                        store_le64(buf + static_cast<size_t>(done) * 8u, *fifo64);
                    else
                        store_le32(buf + static_cast<size_t>(done) * 4u, *fifo32);
                    ++done;
                }
                __asm__ volatile("dmb ld" ::: "memory");
                g_ctl.mmio.wr32(kRegRintSts, kIntRxdr);
                continue;
            }
            if ((rint & kIntDataOver) != 0u) {
                /* Drain any final entries still sitting in FIFO after DATA_OVER. */
                uint32_t tail = fifo_count(g_ctl.mmio.rd32(kRegStatus));
                if (tail > total_entries - done) tail = total_entries - done;
                for (uint32_t i = 0u; i < tail; ++i) {
                    if (wide64)
                        store_le64(buf + static_cast<size_t>(done) * 8u, *fifo64);
                    else
                        store_le32(buf + static_cast<size_t>(done) * 4u, *fifo32);
                    ++done;
                }
                __asm__ volatile("dmb ld" ::: "memory");
                if (done < total_entries) {
                    g_ctl.last_rint = rint;
                    return false;
                }
                break;
            }
        } else {
            uint32_t space = (g_ctl.fifo_depth > count) ? (g_ctl.fifo_depth - count) : 0u;
            if (space > total_entries - done) space = total_entries - done;
            if (space > 0u) {
                for (uint32_t i = 0u; i < space; ++i) {
                    if (wide64)
                        *fifo64 = load_le64(buf + static_cast<size_t>(done) * 8u);
                    else
                        *fifo32 = load_le32(buf + static_cast<size_t>(done) * 4u);
                    ++done;
                }
                __asm__ volatile("dsb st" ::: "memory");
                g_ctl.mmio.wr32(kRegRintSts, kIntTxdr);
                continue;
            }
        }
        if (now_usec() >= deadline) {
            g_ctl.last_rint = rint;
            return false;
        }
    }

    const uint32_t want_done = auto_stop ? (kIntDataOver | kIntAcd) : kIntDataOver;
    const uint64_t end_deadline = now_usec() + 2000000ULL;
    for (;;) {
        const uint32_t rint = g_ctl.mmio.rd32(kRegRintSts);
        if ((rint & (kIntCmdErrMask | kIntDataErrMask)) != 0u) {
            g_ctl.last_rint = rint;
            return false;
        }
        if ((rint & want_done) == want_done) break;
        if (now_usec() >= end_deadline) {
            g_ctl.last_rint = rint;
            return false;
        }
        udelay(5u);
    }
    g_ctl.mmio.wr32(kRegRintSts, 0xFFFFFFFFu);

    if (is_write) {
        if (!wait_not_busy(2000000u)) return false;
        const uint64_t prog_deadline = now_usec() + 2000000ULL;
        for (;;) {
            uint32_t st = 0u;
            if (!send_cmd(13u, g_ctl.rca << 16, RespType::R1, &st)) return false;
            const uint32_t cur_state = (st >> 9) & 0xFu;
            if ((st & (1u << 8)) != 0u && cur_state == 4u) break; /* READY_FOR_DATA & TRAN */
            if (now_usec() >= prog_deadline) return false;
            udelay(50u);
        }
    }
    return true;
}

bool transfer_blocks_locked(uint64_t lba, uint32_t blocks, bool is_read, uint8_t *buf) noexcept {
    if (blocks == 0u || blocks > kMaxChunkBlocks) return false;
    if (!g_ctl.sdhc && lba > (UINT32_MAX / kBlockSize)) return false;
    const uint32_t addr = static_cast<uint32_t>(g_ctl.sdhc ? lba : (lba * kBlockSize));
    const bool multi = (blocks > 1u);
    const uint8_t cmd = is_read ? (multi ? 18u : 17u) : (multi ? 25u : 24u);

    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        if (pio_data_cmd(cmd, addr, !is_read, multi, static_cast<uint32_t>(kBlockSize),
                         blocks * static_cast<uint32_t>(kBlockSize), buf)) {
            return true;
        }
        /* Recovery before retry: flush FIFO, send explicit STOP_TRANSMISSION, wait idle. */
        const uint32_t err_rint = g_ctl.last_rint;
        reset_ctrl(kCtrlFifoReset);
        g_ctl.mmio.wr32(kRegRintSts, 0xFFFFFFFFu);
        uint32_t stop_r = 0u;
        (void)send_cmd(12u, 0u, RespType::R1b, &stop_r);
        (void)wait_not_busy(250000u);
        if (attempt == 0u) {
            klog("[RK3588-SDMMC] %s lba=%llu n=%u failed (rint=%#x) -> retrying\n",
                 is_read ? "read" : "write", static_cast<unsigned long long>(lba), blocks, err_rint);
        }
    }
    return false;
}

bool init_card_locked() noexcept {
    const uint32_t verid = g_ctl.mmio.rd32(kRegVerId);
    const uint32_t hcon = g_ctl.mmio.rd32(kRegHCon);
    const uint32_t cdetect = g_ctl.mmio.rd32(kRegCDetect);
    const uint32_t fifoth0 = g_ctl.mmio.rd32(kRegFifoTh);
    g_ctl.saved_clkdiv = g_ctl.mmio.rd32(kRegClkDiv) & 0xFFu;
    g_ctl.fifo_off = ((verid & 0xFFFFu) >= 0x240Au) ? kRegFifoData : 0x100u;
    g_ctl.fifo_width_bits = hcon_data_width_bits(hcon);
    if (g_ctl.fifo_width_bits != 32u && g_ctl.fifo_width_bits != 64u) {
        g_ctl.fifo_width_bits = 32u;
    }
    const uint32_t rx_wm_probe = ((fifoth0 >> 16) & 0xFFFu) + 1u;
    g_ctl.fifo_depth = (rx_wm_probe >= 16u && rx_wm_probe <= 512u) ? (rx_wm_probe * 2u) : kDefaultFifoDepth;
    if (g_ctl.fifo_depth > kDefaultFifoDepth) g_ctl.fifo_depth = kDefaultFifoDepth;

    klog("[RK3588-SDMMC] probe @ %#llx VERID=%#x HCON=%#x (%u-bit FIFO depth=%u @ +%#x) CDETECT=%#x clkdiv=%u\n",
         static_cast<unsigned long long>(kSdmmcPhys), verid, hcon, g_ctl.fifo_width_bits, g_ctl.fifo_depth,
         g_ctl.fifo_off, cdetect, g_ctl.saved_clkdiv);

    if (verid == 0u || verid == 0xFFFFFFFFu) {
        klog("[RK3588-SDMMC] controller not responding (VERID=%#x)\n", verid);
        return false;
    }

    if (!reset_ctrl(kCtrlReset | kCtrlFifoReset | kCtrlDmaReset)) {
        klog("[RK3588-SDMMC] controller reset timed out\n");
        return false;
    }
    g_ctl.mmio.wr32(kRegPwren, 1u);
    g_ctl.mmio.wr32(kRegIntMask, 0u);
    g_ctl.mmio.wr32(kRegRintSts, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegTmout, 0xFFFFFF40u);
    g_ctl.mmio.wr32(kRegFifoTh, fifoth_value(g_ctl.fifo_depth));
    g_ctl.mmio.wr32(kRegCType, kCType1Bit);

    if (!set_clock_div(kIdClkDiv)) {
        klog("[RK3588-SDMMC] failed to set identification clock (div=%u)\n", kIdClkDiv);
        return false;
    }
    udelay(2000u);

    /* CMD0: GO_IDLE_STATE with 80 initialization clocks. */
    if (!send_cmd(0u, 0u, RespType::None, nullptr, true)) {
        klog("[RK3588-SDMMC] CMD0 failed (rint=%#x)\n", g_ctl.last_rint);
        return false;
    }
    udelay(1000u);

    /* CMD8: SEND_IF_COND (2.7-3.6V, check pattern 0xAA). */
    uint32_t r7 = 0u;
    const bool v2 = send_cmd(8u, 0x1AAu, RespType::R7, &r7) && ((r7 & 0xFFFu) == 0x1AAu);

    /* ACMD41: SD_SEND_OP_COND at 3.3V (no S18R; stays on U-Boot's 3.3V rail). */
    const uint32_t acmd41_arg = (v2 ? 0x40000000u : 0u) | 0x00FF8000u;
    uint32_t ocr = 0u;
    bool ready = false;
    const uint64_t ocr_deadline = now_usec() + 1000000ULL;
    while (now_usec() < ocr_deadline) {
        if (!send_app_cmd(41u, acmd41_arg, RespType::R3, &ocr)) {
            klog("[RK3588-SDMMC] no SD card detected (ACMD41 rint=%#x)\n", g_ctl.last_rint);
            return false;
        }
        if ((ocr & 0x80000000u) != 0u) {
            ready = true;
            break;
        }
        kpi_IOSleep(5u);
    }
    if (!ready) {
        klog("[RK3588-SDMMC] ACMD41 timed out waiting for card ready (ocr=%#x)\n", ocr);
        return false;
    }
    g_ctl.sdhc = (ocr & 0x40000000u) != 0u;

    /* CMD2: ALL_SEND_CID -> decode real card identity. */
    uint32_t cid_raw[4] = {};
    if (!send_cmd(2u, 0u, RespType::R2, cid_raw)) {
        klog("[RK3588-SDMMC] CMD2 failed (rint=%#x)\n", g_ctl.last_rint);
        return false;
    }
    uint32_t cid_sdhci[4] = {};
    dwmmc_r2_to_sdhci(cid_raw, cid_sdhci);
    g_ctl.ident = sd::decode_sdhci_cid(cid_sdhci, g_ctl.sdhc);
    if (!g_ctl.ident.valid) {
        sd::detail::copy_str(g_ctl.ident.vendor, sizeof(g_ctl.ident.vendor), "Rockchip");
        sd::detail::copy_str(g_ctl.ident.product, sizeof(g_ctl.ident.product), "RK3588 SDMMC microSD");
    }

    /* CMD3: SEND_RELATIVE_ADDR. */
    uint32_t r6 = 0u;
    if (!send_cmd(3u, 0u, RespType::R6, &r6)) {
        klog("[RK3588-SDMMC] CMD3 failed (rint=%#x)\n", g_ctl.last_rint);
        return false;
    }
    g_ctl.rca = r6 >> 16;
    if (g_ctl.rca == 0u) return false;

    /* CMD9: SEND_CSD -> capacity. */
    uint32_t csd[4] = {};
    if (!send_cmd(9u, g_ctl.rca << 16, RespType::R2, csd)) {
        klog("[RK3588-SDMMC] CMD9 failed (rint=%#x)\n", g_ctl.last_rint);
        return false;
    }
    g_ctl.block_count = decode_csd_blocks(csd);
    if (g_ctl.block_count == 0ULL) {
        klog("[RK3588-SDMMC] unsupported CSD (%#x %#x %#x %#x)\n", csd[3], csd[2], csd[1], csd[0]);
        return false;
    }
    g_ctl.capacity_bytes = g_ctl.block_count * kBlockSize;

    /* CMD7: SELECT_CARD. */
    uint32_t r7sel = 0u;
    if (!send_cmd(7u, g_ctl.rca << 16, RespType::R1b, &r7sel)) {
        klog("[RK3588-SDMMC] CMD7 failed (rint=%#x)\n", g_ctl.last_rint);
        return false;
    }
    if (!g_ctl.sdhc) {
        uint32_t r16 = 0u;
        (void)send_cmd(16u, static_cast<uint32_t>(kBlockSize), RespType::R1, &r16);
    }

    /* ACMD51 (8-byte SCR) -> switch to 4-bit bus if supported. */
    uint8_t scr[8] = {};
    uint32_t r55 = 0u;
    if (send_cmd(55u, g_ctl.rca << 16, RespType::R1, &r55) &&
        pio_data_cmd(51u, 0u, false, false, 8u, 8u, scr) && (scr[1] & 0x04u) != 0u) {
        uint32_t r6w = 0u;
        if (send_app_cmd(6u, 2u, RespType::R1, &r6w)) {
            g_ctl.mmio.wr32(kRegCType, kCType4Bit);
            g_ctl.bus_4bit = true;
        }
    }

    /* CMD6: switch to High-Speed (50 MHz) if supported, then restore U-Boot's fast CLKDIV. */
    uint8_t sw[64] = {};
    if (v2 && pio_data_cmd(6u, 0x80FFFFF1u, false, false, 64u, 64u, sw) && (sw[16] & 0x0Fu) == 1u) {
        g_ctl.high_speed = true;
    }
    const uint32_t target_div = g_ctl.high_speed ? g_ctl.saved_clkdiv : (g_ctl.saved_clkdiv ? g_ctl.saved_clkdiv : 1u);
    if (!set_clock_div(target_div)) {
        klog("[RK3588-SDMMC] failed to restore fast clock div=%u\n", target_div);
        return false;
    }
    udelay(1000u);

    /* Self-check by reading LBA 0..33 (tests multi-block CMD18+CMD12 + GPT scan);
     * step down divider once if fast clock fails CRC. */
    const uint32_t probe_blks = (g_ctl.block_count >= 34ULL) ? 34u : 2u;
    if (!transfer_blocks_locked(0ULL, probe_blks, true, g_ctl.bounce)) {
        const uint32_t safe_div = (target_div < 4u) ? 4u : (target_div * 2u);
        klog("[RK3588-SDMMC] LBA0 read failed at div=%u -> stepping down to div=%u\n", target_div, safe_div);
        if (!set_clock_div(safe_div) || !transfer_blocks_locked(0ULL, probe_blks, true, g_ctl.bounce)) {
            klog("[RK3588-SDMMC] LBA0 read failed after step-down (rint=%#x)\n", g_ctl.last_rint);
            return false;
        }
    }
    const uint16_t mbr_sig = static_cast<uint16_t>(g_ctl.bounce[510]) | (static_cast<uint16_t>(g_ctl.bounce[511]) << 8);
    const uint64_t gpt_sig = load_le64(g_ctl.bounce + 512);
    g_ctl.has_apfs = (probe_blks >= 34u) &&
                     storage::gpt::prefix(g_ctl.bounce, probe_blks, [](const uint8_t *) { return false; }).hasApfs;
    klog("[RK3588-SDMMC] Ready: '%s' '%s' rev %s (%llu MiB, %s, %s, div=%u, apfs=%d) LBA0 MBR=%#04x LBA1 GPT=%#016llx\n",
         g_ctl.ident.vendor, g_ctl.ident.product, g_ctl.ident.revision,
         static_cast<unsigned long long>(g_ctl.capacity_bytes >> 20), g_ctl.bus_4bit ? "4-bit" : "1-bit",
         g_ctl.high_speed ? "HS" : "DS", g_ctl.active_clkdiv, g_ctl.has_apfs ? 1 : 0, mbr_sig,
         static_cast<unsigned long long>(gpt_sig));
    return true;
}

/* IOBlockStorageDevice vtable callbacks */
const OSMetaClass *mc_getMetaClass(const void *) noexcept { return g_meta.as_meta(); }
OSObject *mc_alloc(const OSMetaClass *) noexcept { return nullptr; }
void dtor_noop(void *) noexcept {}

IOReturn blk_doEjectMedia(void *) noexcept { return kIOReturnUnsupported; }
IOReturn blk_doFormatMedia(void *, uint64_t) noexcept { return kIOReturnUnsupported; }
uint32_t blk_doGetFormatCapacities(const void *, uint64_t *capacities, uint32_t max_count) noexcept {
    if (capacities && max_count >= 1u) capacities[0] = g_ctl.capacity_bytes;
    return 1u;
}
IOReturn blk_doLockUnlockMedia(void *, bool) noexcept { return kIOReturnUnsupported; }
IOReturn blk_doSynchronizeCache(void *) noexcept { return kIOReturnSuccess; }
IOReturn blk_doSynchronize(void *, uint64_t, uint64_t, uint32_t) noexcept { return kIOReturnSuccess; }

char *blk_getVendorString(void *) noexcept { return g_ctl.ident.vendor; }
char *blk_getProductString(void *) noexcept { return g_ctl.ident.product; }
char *blk_getRevisionString(void *) noexcept { return g_ctl.ident.revision; }
char *blk_getAdditionalInfo(void *) noexcept {
    static char s[] = "Project Malum RK3588 dw_mmc SD";
    return s;
}

IOReturn blk_reportBlockSize(void *, uint64_t *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = kBlockSize;
    return kIOReturnSuccess;
}

IOReturn blk_reportMaxValidBlock(void *, uint64_t *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = (g_ctl.block_count > 0u) ? (g_ctl.block_count - 1ULL) : 0ULL;
    return kIOReturnSuccess;
}

IOReturn blk_reportMediaState(void *, bool *media_present, bool *changed_state) noexcept {
    if (media_present) *media_present = __atomic_load_n(&g_ctl.online, __ATOMIC_ACQUIRE);
    if (changed_state) *changed_state = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportEjectability(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportLockability(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportPollRequirements(void *, bool *poll_req, bool *poll_exp) noexcept {
    if (poll_req) *poll_req = false;
    if (poll_exp) *poll_exp = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportRemovability(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportWriteProtection(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_getWriteCacheState(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_setWriteCacheState(void *, bool) noexcept { return kIOReturnUnsupported; }

IOReturn blk_doAsyncReadWrite(void *, IOMemoryDescriptor *buffer, uint64_t block, uint64_t count,
                              IOStorageAttributes *, IOStorageCompletion *completion) noexcept {
    if (!buffer || !completion || !completion->action || !g_ctl.lock) return kIOReturnBadArgument;
    const uint64_t buf_len = kpi_IOMemoryDescriptor_getLength(buffer);
    const IODirection dir = kpi_IOMemoryDescriptor_getDirection(buffer) & 0x3u;
    if (!validate_io_range(block, count, g_ctl.block_count, buf_len) ||
        (dir != kIODirectionIn && dir != kIODirectionOut)) {
        return kIOReturnBadArgument;
    }

    kpi_IOLockLock(g_ctl.lock);
    if (!__atomic_load_n(&g_ctl.online, __ATOMIC_ACQUIRE)) {
        kpi_IOLockUnlock(g_ctl.lock);
        return kIOReturnOffline;
    }

    uint64_t cur_lba = block;
    uint64_t rem = count;
    IOByteCount buf_off = 0u;
    bool ok = true;
    while (rem > 0u) {
        const uint32_t chunk = static_cast<uint32_t>((rem > kMaxChunkBlocks) ? kMaxChunkBlocks : rem);
        const IOByteCount chunk_bytes = static_cast<IOByteCount>(chunk) * kBlockSize;
        if (dir == kIODirectionIn) {
            if (!transfer_blocks_locked(cur_lba, chunk, true, g_ctl.bounce) ||
                kpi_IOMemoryDescriptor_writeBytes(buffer, buf_off, g_ctl.bounce, chunk_bytes) != chunk_bytes) {
                ok = false;
                break;
            }
        } else {
            if (kpi_IOMemoryDescriptor_readBytes(buffer, buf_off, g_ctl.bounce, chunk_bytes) != chunk_bytes ||
                !transfer_blocks_locked(cur_lba, chunk, false, g_ctl.bounce)) {
                ok = false;
                break;
            }
        }
        cur_lba += chunk;
        rem -= chunk;
        buf_off += chunk_bytes;
    }
    kpi_IOLockUnlock(g_ctl.lock);

    complete_storage(completion, ok ? kIOReturnSuccess : kIOReturnIOError, buf_off);
    return kIOReturnSuccess;
}

bool ensure_meta() noexcept {
    if (g_vptr) return true;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok = g_meta.init("RavynRk3588SDMMC", &kpi_gMetaClass_IOBlockStorageDevice, kInstanceSize, mc_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) {
        klog("[RK3588-SDMMC] failed to initialize OSMetaClass\n");
        return false;
    }
    uint64_t *vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    if (!vptr) return false;
    set_vslot(vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(vptr, kpi::kSlotGetMetaClass, mc_getMetaClass);
    set_vslot(vptr, kpi::kSlotBlkDoEjectMedia, blk_doEjectMedia);
    set_vslot(vptr, kpi::kSlotBlkDoFormatMedia, blk_doFormatMedia);
    set_vslot(vptr, kpi::kSlotBlkDoGetFormatCapacities, blk_doGetFormatCapacities);
    set_vslot(vptr, kpi::kSlotBlkDoLockUnlockMedia, blk_doLockUnlockMedia);
    set_vslot(vptr, kpi::kSlotBlkDoSynchronizeCache, blk_doSynchronizeCache);
    set_vslot(vptr, kpi::kSlotBlkGetVendorString, blk_getVendorString);
    set_vslot(vptr, kpi::kSlotBlkGetProductString, blk_getProductString);
    set_vslot(vptr, kpi::kSlotBlkGetRevisionString, blk_getRevisionString);
    set_vslot(vptr, kpi::kSlotBlkGetAdditionalInfo, blk_getAdditionalInfo);
    set_vslot(vptr, kpi::kSlotBlkReportBlockSize, blk_reportBlockSize);
    set_vslot(vptr, kpi::kSlotBlkReportEjectability, blk_reportEjectability);
    set_vslot(vptr, kpi::kSlotBlkReportLockability, blk_reportLockability);
    set_vslot(vptr, kpi::kSlotBlkReportMaxValidBlock, blk_reportMaxValidBlock);
    set_vslot(vptr, kpi::kSlotBlkReportMediaState, blk_reportMediaState);
    set_vslot(vptr, kpi::kSlotBlkReportPollRequirements, blk_reportPollRequirements);
    set_vslot(vptr, kpi::kSlotBlkReportRemovability, blk_reportRemovability);
    set_vslot(vptr, kpi::kSlotBlkReportWriteProtection, blk_reportWriteProtection);
    set_vslot(vptr, kpi::kSlotBlkGetWriteCacheState, blk_getWriteCacheState);
    set_vslot(vptr, kpi::kSlotBlkSetWriteCacheState, blk_setWriteCacheState);
    set_vslot(vptr, kpi::kSlotBlkDoAsyncReadWrite, blk_doAsyncReadWrite);
    set_vslot(vptr, kpi::kSlotBlkDoSynchronize, blk_doSynchronize);
    g_vptr = vptr;
    return true;
}

bool is_ramdisk_root_boot() noexcept {
    char rd[24] = {};
    if (!kpi_PE_parse_boot_argn("rd", rd, sizeof(rd) - 1)) return false;
    const char want[] = "disk1s1";
    for (size_t i = 0; i < sizeof(want); ++i) {
        if (rd[i] != want[i]) return false;
    }
    return true;
}

bool publish_block_device(bool register_now) noexcept {
    if (!ensure_meta()) return false;
    void *obj = kpi_IOMallocData(kInstanceSize);
    if (!obj) return false;
    mem_zero(obj, kInstanceSize);
    kpi_IOBlockStorageDevice_ctor(obj, g_meta.as_meta());
    install_vptr(obj, g_vptr);
    kpi_OSMetaClass_instanceConstructed(g_meta.as_meta());
    if (!kpi_IOBlockStorageDevice_init(obj, nullptr)) {
        klog("[RK3588-SDMMC] IOBlockStorageDevice::init failed\n");
        return false;
    }

    auto *svc = static_cast<IOService *>(obj);
    kpi_IORegistryEntry_setName(svc, "RavynRk3588SDMMC", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "RavynRk3588SDMMC");
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumByteCountRead", kBounceBytes, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumByteCountWrite", kBounceBytes, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumBlockCountRead", kMaxChunkBlocks, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumBlockCountWrite", kMaxChunkBlocks, 64u);
    storage_props::publish(svc, {g_ctl.ident.vendor, g_ctl.ident.product, g_ctl.ident.revision, nullptr,
                                 "Solid State", "Secure Digital", "Internal"});

    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(svc, resources)) {
        klog("[RK3588-SDMMC] attach to IOResources failed\n");
        return false;
    }
    g_ctl.svc = svc;
    kpi_IOService_start(svc, resources);
    if (!register_now) {
        g_ctl.publish_deferred = true;
        klog("[RK3588-SDMMC] deferring IOService registration until after IOFindBSDRoot\n");
        return true;
    }
    kpi_IOService_registerService(svc, 0u);
    klog("[RK3588-SDMMC] Registered IOBlockStorageDevice '%s' (%llu MiB)\n", g_ctl.ident.product,
         static_cast<unsigned long long>(g_ctl.capacity_bytes >> 20));
    return true;
}

} // namespace

bool register_service() noexcept {
    if (__atomic_load_n(&g_ctl.online, __ATOMIC_ACQUIRE)) return true;
    int sd_arg = 1;
    if (kpi_PE_parse_boot_argn("malum_sd", &sd_arg, sizeof(sd_arg)) && sd_arg == 0) {
        klog("[RK3588-SDMMC] disabled via boot-arg malum_sd=0\n");
        return false;
    }
    g_ctl.lock = kpi_IOLockAlloc();
    g_ctl.bounce = static_cast<uint8_t *>(kpi_IOMallocData(kBounceBytes));
    if (!g_ctl.lock || !g_ctl.bounce) {
        klog("[RK3588-SDMMC] failed to allocate lock/bounce buffer\n");
        return false;
    }
    if (!g_ctl.mmio.map(kSdmmcPhys, kSdmmcSize)) {
        klog("[RK3588-SDMMC] ml_io_map(%#llx) failed\n", static_cast<unsigned long long>(kSdmmcPhys));
        return false;
    }

    kpi_IOLockLock(g_ctl.lock);
    const bool ok = init_card_locked();
    kpi_IOLockUnlock(g_ctl.lock);
    if (!ok) return false;

    __atomic_store_n(&g_ctl.online, true, __ATOMIC_RELEASE);
    const bool publish_now = g_ctl.has_apfs && !is_ramdisk_root_boot();
    return publish_block_device(publish_now);
}

void root_device_resolved() noexcept {
    if (g_ctl.online && g_ctl.publish_deferred && g_ctl.svc) {
        g_ctl.publish_deferred = false;
        klog("[RK3588-SDMMC] root device resolved -> registering deferred microSD now\n");
        kpi_IOService_registerService(g_ctl.svc, 0u);
    }
}

} // namespace ravyn::rk3588_dwmmc
