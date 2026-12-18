/*
 * Project Malum — BCM2712 SDIO2 Host Controller Driver (0x10_0110_0000)
 *
 * Drives the onboard Raspberry Pi 5 CYW43455 Wi-Fi SDIO bus:
 *   - BCM2712 main pinctrl (0x10_7d50_4100): C0 and D0 stepping pinmux & pulls
 *     for gpio28 (WL_REG_ON) and gpio30..35 (sd2 CLK/CMD/DAT0..3)
 *   - BCM2712 main GIO (0x10_7d50_8500): bank 0 pin 28 WL_REG_ON power-cycle
 *     with 150 ms startup delay per bcm2712-rpi-5-b-base.dtsi
 *   - BCM2712 SDHCI v3.0 SDIO2 (0x10_0110_0000 + CFG @ +0x400):
 *     CMD5/CMD3/CMD7 enumeration, CIS MANFID parsing, 4-bit bus width, High-Speed
 *     clocking, CMD52 direct byte R/W, and CMD53 multi-block/byte extended R/W.
 */

#include "sdio_bcm2712.hpp"
#include "board_info.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"
#include "wifi_sdio_perf.hpp"

namespace ravyn::sdio {

namespace {

// BCM2712 physical bases (verified against Linux bcm2712.dtsi & pinctrl-bcm2712.c)
inline constexpr uint64_t kSdio2Phys = 0x1001100000ULL;
inline constexpr uint64_t kPinctrlPhys = 0x107d504100ULL;
inline constexpr uint64_t kGioPhys = 0x107d508500ULL;

// BCM2712 GIO bank 0 register offsets (gpio-brcmstb.c)
inline constexpr uint32_t kGioOden = 0x00u;
inline constexpr uint32_t kGioData = 0x04u;
inline constexpr uint32_t kGioIoDir = 0x08u;
inline constexpr uint32_t kWlRegOnBit = (1u << 28);

// BCM2712 pinctrl pull encodings (pinctrl-bcm2712.c)
inline constexpr uint32_t kPullNone = 0u;
inline constexpr uint32_t kPullUp = 2u;

// SDHCI v3.0 standard register offsets
inline constexpr uint32_t kRegBlkSizeCnt = 0x04u;
inline constexpr uint32_t kRegArg = 0x08u;
inline constexpr uint32_t kRegXferCmd = 0x0Cu;
inline constexpr uint32_t kRegResp0 = 0x10u;
inline constexpr uint32_t kRegDataPort = 0x20u;
inline constexpr uint32_t kRegPresent = 0x24u;
inline constexpr uint32_t kRegHostCtl1 = 0x28u;
inline constexpr uint32_t kRegClockCtl = 0x2Cu;
inline constexpr uint32_t kRegIntStatus = 0x30u;
inline constexpr uint32_t kRegIntStsEn = 0x34u;
inline constexpr uint32_t kRegIntSigEn = 0x38u;
inline constexpr uint32_t kRegHostCtl2_16 = 0x3Eu;
inline constexpr uint32_t kRegCap0 = 0x40u;

// BCM2712 SDIO_CFG register block (+0x400)
inline constexpr uint32_t kCfgBase = 0x400u;
inline constexpr uint32_t kCfgSdPinSel = kCfgBase + 0x044u;
inline constexpr uint32_t kCfgMax50MhzMode = kCfgBase + 0x1ACu;

// SDHCI command response flags (upper 16 bits of kRegXferCmd)
inline constexpr uint32_t kRespNone = 0x00u;
inline constexpr uint32_t kResp48 = 0x02u | 0x08u | 0x10u; // R1/R5/R6 (CRC+IDX)
inline constexpr uint32_t kResp48NoCrc = 0x02u;            // R4 (CMD5)

// SDIO CCCR addresses (Function 0)
inline constexpr uint32_t kCccrSdioRev = 0x00u;
inline constexpr uint32_t kCccrIoEx = 0x02u;
inline constexpr uint32_t kCccrIoRx = 0x03u;
inline constexpr uint32_t kCccrIntEx = 0x04u;
inline constexpr uint32_t kCccrBusIf = 0x07u;
inline constexpr uint32_t kCccrCaps = 0x08u;
inline constexpr uint32_t kCccrCisPtr0 = 0x09u;
inline constexpr uint32_t kCccrHighSpeed = 0x13u;

inline constexpr uint16_t kDefaultF1BlkSz = 64u;
inline constexpr uint16_t kDefaultF2BlkSz = 512u;

struct PinMuxDesc {
    uint8_t mux_reg;   // 32-bit word index in pinctrl
    uint8_t mux_field; // 4-bit nibble index (0..7)
    uint8_t fsel;      // 0 = GPIO, 1..8 = alt func
    uint8_t pad_reg;   // 32-bit word index in pinctrl
    uint8_t pad_field; // 2-bit field index (0..15)
    uint8_t pull;      // 0 = NONE, 1 = DOWN, 2 = UP
};

// Verified against Linux drivers/pinctrl/bcm/pinctrl-bcm2712.c (C0 stepping, e.g. 0xd04170)
inline constexpr PinMuxDesc kPinsC0[] = {
    {3u, 4u, 0u, 9u, 5u, kPullNone}, // gpio28: WL_REG_ON (GPIO)
    {3u, 6u, 4u, 9u, 7u, kPullNone}, // gpio30: sd2 CLK
    {3u, 7u, 4u, 9u, 8u, kPullUp},   // gpio31: sd2 CMD
    {4u, 0u, 4u, 9u, 9u, kPullUp},   // gpio32: sd2 DAT0
    {4u, 1u, 3u, 9u, 10u, kPullUp},  // gpio33: sd2 DAT1
    {4u, 2u, 4u, 9u, 11u, kPullUp},  // gpio34: sd2 DAT2
    {4u, 3u, 3u, 9u, 12u, kPullUp},  // gpio35: sd2 DAT3
};

// Verified against Linux drivers/pinctrl/bcm/pinctrl-bcm2712.c (D0 stepping, e.g. 0xd04171)
inline constexpr PinMuxDesc kPinsD0[] = {
    {2u, 4u, 0u, 5u, 10u, kPullNone}, // gpio28: WL_REG_ON (GPIO)
    {2u, 6u, 1u, 5u, 12u, kPullNone}, // gpio30: sd2 CLK
    {2u, 7u, 1u, 5u, 13u, kPullUp},   // gpio31: sd2 CMD
    {3u, 0u, 1u, 5u, 14u, kPullUp},   // gpio32: sd2 DAT0
    {3u, 1u, 1u, 6u, 0u, kPullUp},    // gpio33: sd2 DAT1
    {3u, 2u, 1u, 6u, 1u, kPullUp},    // gpio34: sd2 DAT2
    {3u, 3u, 1u, 6u, 2u, kPullUp},    // gpio35: sd2 DAT3
};

struct Host {
    MmioRegion mmio;
    MmioRegion pinctrl;
    MmioRegion gio;
    IOLock *lock;
    uint32_t base_clock_hz;
    uint16_t func_blk_sz[8];
    CardInfo info;
    bool ready;
};

Host *g_host = nullptr;

void apply_pinmux_and_power_on() noexcept {
    const uint32_t rev = mbox::board_revision();
    const bool is_d0 = board::is_bcm2712_d0(rev);
    const PinMuxDesc *table = is_d0 ? kPinsD0 : kPinsC0;
    const size_t count =
        is_d0 ? (sizeof(kPinsD0) / sizeof(kPinsD0[0])) : (sizeof(kPinsC0) / sizeof(kPinsC0[0]));

    for (size_t i = 0u; i < count; ++i) {
        const PinMuxDesc &p = table[i];
        const uint32_t mux_off = static_cast<uint32_t>(p.mux_reg) * 4u;
        const uint32_t mux_sh = static_cast<uint32_t>(p.mux_field) * 4u;
        uint32_t v = g_host->pinctrl.rd32(mux_off);
        v = (v & ~(0xFu << mux_sh)) | ((static_cast<uint32_t>(p.fsel) & 0xFu) << mux_sh);
        g_host->pinctrl.wr32(mux_off, v);

        const uint32_t pad_off = static_cast<uint32_t>(p.pad_reg) * 4u;
        const uint32_t pad_sh = static_cast<uint32_t>(p.pad_field) * 2u;
        uint32_t pv = g_host->pinctrl.rd32(pad_off);
        pv = (pv & ~(0x3u << pad_sh)) | ((static_cast<uint32_t>(p.pull) & 0x3u) << pad_sh);
        g_host->pinctrl.wr32(pad_off, pv);
    }

    // Power-cycle WL_REG_ON (gio bank 0 pin 28, active-high, push-pull output):
    // assert LOW for 20 ms to guarantee clean CYW43455 reset across warm reboots,
    // then drive HIGH and wait 150 ms per bcm2712-rpi-5-b-base.dtsi.
    uint32_t oden = g_host->gio.rd32(kGioOden);
    g_host->gio.wr32(kGioOden, oden & ~kWlRegOnBit);

    uint32_t data = g_host->gio.rd32(kGioData);
    g_host->gio.wr32(kGioData, data & ~kWlRegOnBit);

    uint32_t iodir = g_host->gio.rd32(kGioIoDir);
    g_host->gio.wr32(kGioIoDir, iodir & ~kWlRegOnBit); // 0 = output

    kpi_IOSleep(20u);

    data = g_host->gio.rd32(kGioData);
    g_host->gio.wr32(kGioData, data | kWlRegOnBit);
    kpi_IOSleep(150u);
}

bool reset_host(uint8_t mask) noexcept {
    uint32_t clk = g_host->mmio.rd32(kRegClockCtl);
    g_host->mmio.wr32(kRegClockCtl, clk | (static_cast<uint32_t>(mask) << 24));
    for (int i = 0; i < 10000; ++i) {
        if ((g_host->mmio.rd32(kRegClockCtl) & (static_cast<uint32_t>(mask) << 24)) == 0u) return true;
        udelay(10u);
    }
    return false;
}

bool set_clock_hz(uint32_t target_hz) noexcept {
    uint32_t clk = g_host->mmio.rd32(kRegClockCtl);
    clk &= ~0x0000FFFFu;
    g_host->mmio.wr32(kRegClockCtl, clk);
    udelay(20u);

    uint32_t base = g_host->base_clock_hz ? g_host->base_clock_hz : 200000000u;
    uint32_t div = 0u;
    if (target_hz < base) {
        div = (base + (2u * target_hz) - 1u) / (2u * target_hz);
        if (div == 0u) div = 1u;
        if (div > 1023u) div = 1023u;
    }

    uint32_t freq_bits = ((div & 0xFFu) << 8) | (((div >> 8) & 0x3u) << 6);
    clk = (g_host->mmio.rd32(kRegClockCtl) & 0xFFFF0000u) | freq_bits | 0x01u; // ICE=1
    g_host->mmio.wr32(kRegClockCtl, clk);

    bool stable = false;
    for (int i = 0; i < 10000; ++i) {
        if (g_host->mmio.rd32(kRegClockCtl) & 0x02u) {
            stable = true;
            break;
        }
        udelay(10u);
    }
    if (!stable) return false;

    g_host->mmio.wr32(kRegClockCtl, g_host->mmio.rd32(kRegClockCtl) | 0x04u); // SDCLKEN=1
    udelay(50u);
    g_host->info.clock_mhz = (div == 0u) ? (base / 1000000u) : (base / (2u * div * 1000000u));
    return true;
}

void clear_cmd_dat_error_locked() noexcept {
    g_host->mmio.wr32(kRegIntStatus, 0xFFFF00FFu); // preserve bit 8 (Card IRQ)
    (void)reset_host(0x06u);                       // SW reset CMD + DAT
}

bool wait_inhibit_clear_locked(uint32_t mask) noexcept {
    for (uint32_t i = 0u; i < 50000u; ++i) {
        if ((g_host->mmio.rd32(kRegPresent) & mask) == 0u) return true;
        if (i < wifi_perf::kCmdSpinIters) {
            __asm__ volatile("yield");
        } else {
            udelay(1u);
        }
    }
    return false;
}

bool send_cmd_locked(uint32_t cmd_idx, uint32_t arg, uint32_t resp_flags, uint32_t *resp0) noexcept {
    if (!wait_inhibit_clear_locked(0x01u)) return false;

    g_host->mmio.wr32(kRegIntStatus, 0xFFFF00FFu); // clear CMD/ERR bits, keep Card IRQ
    g_host->mmio.wr32(kRegArg, arg);

    const uint32_t cmd_reg = ((cmd_idx & 0x3Fu) << 8) | (resp_flags & 0xFFu);
    g_host->mmio.wr32(kRegXferCmd, cmd_reg << 16);

    for (uint32_t i = 0u; i < 100000u; ++i) {
        const uint32_t st = g_host->mmio.rd32(kRegIntStatus);
        if (st & 0x00008000u) {
            clear_cmd_dat_error_locked();
            return false;
        }
        if (st & 0x00000001u) { // Command Complete
            g_host->mmio.wr32(kRegIntStatus, 0x00000001u);
            if (resp0) *resp0 = g_host->mmio.rd32(kRegResp0);
            return true;
        }
        if (i < wifi_perf::kCmdSpinIters) {
            __asm__ volatile("yield");
        } else {
            udelay(1u);
        }
    }
    clear_cmd_dat_error_locked();
    return false;
}

bool cmd52_locked(bool write, uint8_t func, uint32_t addr, uint8_t in_val, uint8_t *out_val) noexcept {
    if (func > 7u || addr > 0x1FFFFu) return false;
    const uint32_t arg = (write ? (1u << 31) : 0u) | (static_cast<uint32_t>(func & 7u) << 28) |
                         ((addr & 0x1FFFFu) << 9) | (write ? static_cast<uint32_t>(in_val) : 0u);
    uint32_t r5 = 0u;
    if (!send_cmd_locked(52u, arg, kResp48, &r5)) return false;
    // R5 response flags in bits [15:8]: error bits are 0xCB (CRC, illegal cmd, err, func, range)
    const uint8_t r5_flags = static_cast<uint8_t>((r5 >> 8) & 0xFFu);
    if ((r5_flags & 0xCBu) != 0u) return false;
    if (out_val) *out_val = static_cast<uint8_t>(r5 & 0xFFu);
    return true;
}

// Single CMD53 PIO transfer: either block mode (blocks >= 1, blk_sz == func_blk_sz)
// or byte mode (blocks == 1, blk_sz == 1..512).
bool cmd53_chunk_locked(bool write, uint8_t func, uint32_t addr, bool incr_addr, bool block_mode,
                        uint16_t blk_sz, uint16_t blocks, uint8_t *buf) noexcept {
    if (func > 7u || addr > 0x1FFFFu || blk_sz == 0u || blocks == 0u || blocks > 511u) return false;
    if (!wait_inhibit_clear_locked(0x03u)) return false;

    const uint32_t count_field =
        block_mode ? static_cast<uint32_t>(blocks) : (blk_sz == 512u ? 0u : static_cast<uint32_t>(blk_sz));
    const uint32_t arg = (write ? (1u << 31) : 0u) | (static_cast<uint32_t>(func & 7u) << 28) |
                         (block_mode ? (1u << 27) : 0u) | (incr_addr ? (1u << 26) : 0u) |
                         ((addr & 0x1FFFFu) << 9) | (count_field & 0x1FFu);

    g_host->mmio.wr32(kRegIntStatus, 0xFFFF00FFu);
    // SDHCI Block Size (bits 11:0) + 512 KiB host DMA boundary (7 << 12) + Block Count (31:16)
    const uint32_t blk_reg =
        (static_cast<uint32_t>(blocks) << 16) | (7u << 12) | (static_cast<uint32_t>(blk_sz) & 0xFFFu);
    g_host->mmio.wr32(kRegBlkSizeCnt, blk_reg);
    g_host->mmio.wr32(kRegArg, arg);

    uint32_t xfer_mode = write ? 0x00u : 0x10u; // bit 4 = DATA_READ
    if (block_mode) {
        xfer_mode |= 0x02u;                  // BCE (Block Count Enable)
        if (blocks > 1u) xfer_mode |= 0x20u; // MULTI_BLK_SEL
    }
    const uint32_t cmd_reg = (53u << 8) | kResp48 | 0x20u; // bit 5 = DATA_PRESENT
    g_host->mmio.wr32(kRegXferCmd, (cmd_reg << 16) | xfer_mode);

    // Wait for Command Complete first
    bool cmd_done = false;
    for (uint32_t i = 0u; i < 100000u; ++i) {
        const uint32_t st = g_host->mmio.rd32(kRegIntStatus);
        if (st & 0x00008000u) {
            clear_cmd_dat_error_locked();
            return false;
        }
        if (st & 0x00000001u) {
            g_host->mmio.wr32(kRegIntStatus, 0x00000001u);
            cmd_done = true;
            break;
        }
        if (i < wifi_perf::kCmdSpinIters) {
            __asm__ volatile("yield");
        } else {
            udelay(1u);
        }
    }
    if (!cmd_done) {
        clear_cmd_dat_error_locked();
        return false;
    }

    const uint32_t r5 = g_host->mmio.rd32(kRegResp0);
    if (((r5 >> 8) & 0xCBu) != 0u) {
        clear_cmd_dat_error_locked();
        return false;
    }

    // Stream PIO FIFO words block by block directly through DATA_PORT with one DSB per block.
    auto *data_port = reinterpret_cast<volatile uint32_t *>(g_host->mmio.raw() + kRegDataPort);
    const uint32_t ready_bit = write ? 0x00000010u : 0x00000020u; // BWR / BRR
    uint8_t *cur = buf;
    for (uint16_t b = 0u; b < blocks; ++b) {
        bool brdy = false;
        for (uint32_t i = 0u; i < 200000u; ++i) {
            const uint32_t st = g_host->mmio.rd32(kRegIntStatus);
            if (st & 0x00008000u) {
                clear_cmd_dat_error_locked();
                return false;
            }
            if (st & ready_bit) {
                g_host->mmio.wr32(kRegIntStatus, ready_bit);
                brdy = true;
                break;
            }
            if (i < wifi_perf::kBlkReadySpinIters) {
                __asm__ volatile("yield");
            } else {
                udelay(1u);
            }
        }
        if (!brdy) {
            clear_cmd_dat_error_locked();
            return false;
        }

        if (write) {
            wifi_perf::pio_write_block(data_port, cur, blk_sz);
        } else {
            wifi_perf::pio_read_block(data_port, cur, blk_sz);
        }
        __asm__ volatile("dsb sy" ::: "memory");
        cur += blk_sz;
    }

    // Wait for Transfer Complete (bit 1)
    for (uint32_t i = 0u; i < 100000u; ++i) {
        const uint32_t st = g_host->mmio.rd32(kRegIntStatus);
        if (st & 0x00008000u) {
            clear_cmd_dat_error_locked();
            return false;
        }
        if (st & 0x00000002u) {
            g_host->mmio.wr32(kRegIntStatus, 0x00000002u);
            return true;
        }
        if (i < wifi_perf::kCmdSpinIters) {
            __asm__ volatile("yield");
        } else {
            udelay(1u);
        }
    }
    clear_cmd_dat_error_locked();
    return false;
}

bool cmd53_xfer(bool write, uint8_t func, uint32_t addr, bool incr_addr, uint8_t *buf,
                uint32_t len) noexcept {
    if (!g_host || !g_host->ready || !buf || len == 0u || func > 7u) return false;
    kpi_IOLockLock(g_host->lock);

    const uint16_t bsz = g_host->func_blk_sz[func] ? g_host->func_blk_sz[func] : 64u;
    uint32_t rem = len;
    uint32_t cur_addr = addr;
    uint8_t *cur = buf;
    bool ok = true;

    // 1. Multi-block transfers for full blocks (up to 511 blocks per CMD53)
    while (ok && rem >= bsz) {
        uint32_t nblks = rem / bsz;
        if (nblks > 511u) nblks = 511u;
        ok = cmd53_chunk_locked(write, func, cur_addr, incr_addr, true, bsz, static_cast<uint16_t>(nblks),
                                cur);
        const uint32_t chunk = nblks * bsz;
        cur += chunk;
        rem -= chunk;
        if (incr_addr) cur_addr += chunk;
    }

    // 2. Byte-mode transfer for trailing bytes (< bsz, max 512 bytes)
    while (ok && rem > 0u) {
        const uint16_t chunk = (rem > 512u) ? 512u : static_cast<uint16_t>(rem);
        ok = cmd53_chunk_locked(write, func, cur_addr, incr_addr, false, chunk, 1u, cur);
        cur += chunk;
        rem -= chunk;
        if (incr_addr) cur_addr += chunk;
    }

    kpi_IOLockUnlock(g_host->lock);
    return ok;
}

void parse_common_cis_manfid_locked() noexcept {
    uint8_t b0 = 0u, b1 = 0u, b2 = 0u;
    if (!cmd52_locked(false, 0u, kCccrCisPtr0, 0u, &b0) ||
        !cmd52_locked(false, 0u, kCccrCisPtr0 + 1u, 0u, &b1) ||
        !cmd52_locked(false, 0u, kCccrCisPtr0 + 2u, 0u, &b2)) {
        return;
    }
    uint32_t ptr =
        static_cast<uint32_t>(b0) | (static_cast<uint32_t>(b1) << 8) | (static_cast<uint32_t>(b2) << 16);
    if (ptr < 0x1000u || ptr >= 0x17000u) return;

    for (uint32_t iter = 0u; iter < 32u && ptr + 6u < 0x18000u; ++iter) {
        uint8_t code = 0u;
        if (!cmd52_locked(false, 0u, ptr, 0u, &code)) break;
        if (code == 0xFFu) break; // CISTPL_END
        if (code == 0x00u) {
            ptr += 1u;
            continue;
        }
        uint8_t link = 0u;
        if (!cmd52_locked(false, 0u, ptr + 1u, 0u, &link)) break;
        if (code == 0x20u && link >= 4u) { // CISTPL_MANFID
            uint8_t m[4] = {};
            bool ok = true;
            for (uint32_t k = 0u; k < 4u; ++k) {
                if (!cmd52_locked(false, 0u, ptr + 2u + k, 0u, &m[k])) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                g_host->info.vendor_id = static_cast<uint16_t>(m[0]) | (static_cast<uint16_t>(m[1]) << 8);
                g_host->info.device_id = static_cast<uint16_t>(m[2]) | (static_cast<uint16_t>(m[3]) << 8);
            }
            return;
        }
        ptr += 2u + static_cast<uint32_t>(link);
    }
}

bool set_func_block_size_locked(uint8_t func, uint16_t block_size) noexcept {
    if (func < 1u || func > 7u || block_size == 0u || block_size > 2048u) return false;
    const uint32_t fbr_base = static_cast<uint32_t>(func) * 0x100u;
    if (!cmd52_locked(true, 0u, fbr_base + 0x10u, static_cast<uint8_t>(block_size & 0xFFu), nullptr))
        return false;
    if (!cmd52_locked(true, 0u, fbr_base + 0x11u, static_cast<uint8_t>((block_size >> 8) & 0xFFu), nullptr))
        return false;
    g_host->func_blk_sz[func] = block_size;
    return true;
}

bool set_func_enable_locked(uint8_t func, bool enable, uint32_t timeout_ms) noexcept {
    if (func < 1u || func > 7u) return false;
    const uint8_t bit = static_cast<uint8_t>(1u << func);
    uint8_t ioex = 0u;
    if (!cmd52_locked(false, 0u, kCccrIoEx, 0u, &ioex)) return false;
    ioex = enable ? static_cast<uint8_t>(ioex | bit) : static_cast<uint8_t>(ioex & ~bit);
    if (!cmd52_locked(true, 0u, kCccrIoEx, ioex, nullptr)) return false;

    if (!enable) return true;
    const uint32_t loops = (timeout_ms == 0u ? 500u : timeout_ms);
    for (uint32_t i = 0u; i < loops; ++i) {
        uint8_t iorx = 0u;
        if (cmd52_locked(false, 0u, kCccrIoRx, 0u, &iorx) && (iorx & bit) != 0u) return true;
        udelay(1000u);
    }
    return false;
}

} // namespace

bool init() noexcept {
    if (g_host && g_host->ready) return true;

    g_host = static_cast<Host *>(kpi_IOMallocData(sizeof(Host)));
    if (!g_host) return false;
    mem_zero(g_host, sizeof(Host));
    g_host->lock = kpi_IOLockAlloc();
    if (!g_host->lock) return false;

    const bool is_d0 = board::is_bcm2712_d0(mbox::board_revision());
    if (!g_host->mmio.map(kSdio2Phys, 0x1000u) || !g_host->pinctrl.map(kPinctrlPhys, is_d0 ? 0x20u : 0x30u) ||
        !g_host->gio.map(kGioPhys, 0x1000u)) {
        klog("[PI5-SDIO2] Failed to map SDIO2/pinctrl/gio MMIO\n");
        return false;
    }

    apply_pinmux_and_power_on();

    // Reset SDIO2 host controller
    if (!reset_host(0x01u)) {
        klog("[PI5-SDIO2] Host SW reset timeout\n");
        return false;
    }

    // Read base clock from CAP0 bits [15:8] (MHz)
    const uint32_t cap0 = g_host->mmio.rd32(kRegCap0);
    uint32_t cap_mhz = (cap0 >> 8) & 0xFFu;
    if (cap_mhz == 0u) cap_mhz = 200u;
    g_host->base_clock_hz = cap_mhz * 1000000u;

    // Configure BCM2712 SDIO_CFG: SD pin select + allow up to 50 MHz cleanly
    uint32_t pin_sel = g_host->mmio.rd32(kCfgSdPinSel);
    g_host->mmio.wr32(kCfgSdPinSel, (pin_sel & ~0x3u) | 0x2u);
    g_host->mmio.wr32(kCfgMax50MhzMode, g_host->mmio.rd32(kCfgMax50MhzMode) & ~0x80000000u);

    // 3.3V bus power ON (HOST_CTL1 bits [11:8] = 0x0F -> 3.3V + PWR_ON)
    g_host->mmio.wr32(kRegHostCtl1, 0x00000F00u);
    // Data timeout counter = max (0xE << 16)
    g_host->mmio.wr32(kRegClockCtl, (0xEu << 16));
    // Enable normal + error interrupt status bits (keep signal masked; polling + worker thread)
    g_host->mmio.wr32(kRegIntStsEn, 0x027F013Fu);
    g_host->mmio.wr32(kRegIntSigEn, 0u);
    g_host->mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);

    if (!set_clock_hz(400000u)) {
        klog("[PI5-SDIO2] Failed to lock 400 kHz init clock (CAP0=0x%08x)\n", cap0);
        return false;
    }

    // Soft-reset any lingering SDIO state via CMD52 CCCR Abort, then CMD0 + CMD5 inquiry
    uint32_t r4 = 0u;
    (void)send_cmd_locked(0u, 0u, kRespNone, nullptr);
    udelay(2000u);

    if (!send_cmd_locked(5u, 0u, kResp48NoCrc, &r4)) {
        klog("[PI5-SDIO2] CMD5 inquiry failed (CAP0=0x%08x PSTATE=0x%08x)\n", cap0,
             g_host->mmio.rd32(kRegPresent));
        return false;
    }

    const uint8_t nfuncs = static_cast<uint8_t>((r4 >> 28) & 0x7u);
    const uint32_t ocr = r4 & 0x00FF8000u;
    if (nfuncs < 2u || ocr == 0u) {
        klog("[PI5-SDIO2] Unexpected CMD5 R4=0x%08x (funcs=%u)\n", r4, nfuncs);
        return false;
    }

    // Poll CMD5 with accepted 3.3V OCR window until C (bit 31) ready
    bool ocr_ready = false;
    for (int i = 0; i < 200; ++i) {
        if (!send_cmd_locked(5u, ocr, kResp48NoCrc, &r4)) return false;
        if (r4 & 0x80000000u) {
            ocr_ready = true;
            break;
        }
        udelay(5000u);
    }
    if (!ocr_ready) {
        klog("[PI5-SDIO2] CMD5 OCR ready timeout (R4=0x%08x)\n", r4);
        return false;
    }

    // CMD3: publish Relative Card Address (RCA)
    uint32_t r6 = 0u;
    if (!send_cmd_locked(3u, 0u, kResp48, &r6)) {
        klog("[PI5-SDIO2] CMD3 failed\n");
        return false;
    }
    const uint16_t rca = static_cast<uint16_t>((r6 >> 16) & 0xFFFFu);
    if (rca == 0u) {
        klog("[PI5-SDIO2] CMD3 returned zero RCA (R6=0x%08x)\n", r6);
        return false;
    }

    // CMD7: select card
    uint32_t r1 = 0u;
    if (!send_cmd_locked(7u, static_cast<uint32_t>(rca) << 16, kResp48, &r1)) {
        klog("[PI5-SDIO2] CMD7 select failed\n");
        return false;
    }

    g_host->info.rca = rca;
    g_host->info.num_funcs = nfuncs;

    uint8_t cccr0 = 0u, caps = 0u, hs = 0u;
    (void)cmd52_locked(false, 0u, kCccrSdioRev, 0u, &cccr0);
    (void)cmd52_locked(false, 0u, kCccrCaps, 0u, &caps);
    (void)cmd52_locked(false, 0u, kCccrHighSpeed, 0u, &hs);
    g_host->info.cccr_rev = cccr0 & 0x0Fu;
    g_host->info.sdio_rev = (cccr0 >> 4) & 0x0Fu;
    g_host->info.card_caps = caps;

    parse_common_cis_manfid_locked();

    // Switch to 4-bit SDIO bus + disable CD pull-up on DAT3 (ECSI | 4-bit = 0x82)
    if (cmd52_locked(true, 0u, kCccrBusIf, 0x82u, nullptr)) {
        uint32_t hc1 = g_host->mmio.rd32(kRegHostCtl1);
        g_host->mmio.wr32(kRegHostCtl1, hc1 | 0x00000002u); // DTW=4-bit
        g_host->info.four_bit = true;
    }

    // Enable High-Speed mode (50 MHz) if card supports SHS (bit 0), else 25 MHz
    bool hs_ok = false;
    if ((hs & 0x01u) != 0u && cmd52_locked(true, 0u, kCccrHighSpeed, 0x02u, nullptr)) {
        uint32_t hc1 = g_host->mmio.rd32(kRegHostCtl1);
        g_host->mmio.wr32(kRegHostCtl1, hc1 | 0x00000004u); // HSE=1
        // Set Host Control 2 UHS mode = SDR25/HS-safe (0)
        g_host->mmio.wr16(kRegHostCtl2_16, 0u);
        hs_ok = set_clock_hz(50000000u);
    }
    if (!hs_ok) {
        (void)set_clock_hz(25000000u);
    }
    g_host->info.high_speed = hs_ok;

    // Enable Function 1 (backplane) and set F1=64B, F2=512B block sizes
    if (!set_func_enable_locked(1u, true, 1000u)) {
        klog("[PI5-SDIO2] Failed to enable SDIO Function 1\n");
        return false;
    }
    (void)set_func_block_size_locked(1u, kDefaultF1BlkSz);
    (void)set_func_block_size_locked(2u, kDefaultF2BlkSz);
    // Enable master + F1/F2 interrupts in CCCR INTEx
    (void)cmd52_locked(true, 0u, kCccrIntEx, 0x07u, nullptr);

    g_host->ready = true;
    klog("[PI5-SDIO2] ONLINE! RCA=0x%04x MANFID=%04x:%04x funcs=%u %ubit %uMHz%s CCCR=0x%02x\n",
         g_host->info.rca, g_host->info.vendor_id, g_host->info.device_id, g_host->info.num_funcs,
         g_host->info.four_bit ? 4u : 1u, g_host->info.clock_mhz, g_host->info.high_speed ? " HS" : "",
         cccr0);
    return true;
}

bool is_ready() noexcept {
    return g_host && g_host->ready;
}

const CardInfo &card_info() noexcept {
    static const CardInfo kEmpty{};
    return g_host ? g_host->info : kEmpty;
}

bool cmd52_read(uint8_t func, uint32_t addr, uint8_t &out_val) noexcept {
    if (!g_host || !g_host->ready) return false;
    kpi_IOLockLock(g_host->lock);
    const bool ok = cmd52_locked(false, func, addr, 0u, &out_val);
    kpi_IOLockUnlock(g_host->lock);
    return ok;
}

bool cmd52_write(uint8_t func, uint32_t addr, uint8_t val) noexcept {
    if (!g_host || !g_host->ready) return false;
    kpi_IOLockLock(g_host->lock);
    const bool ok = cmd52_locked(true, func, addr, val, nullptr);
    kpi_IOLockUnlock(g_host->lock);
    return ok;
}

bool cmd53_read(uint8_t func, uint32_t addr, bool incr_addr, void *dst, uint32_t len) noexcept {
    return cmd53_xfer(false, func, addr, incr_addr, static_cast<uint8_t *>(dst), len);
}

bool cmd53_write(uint8_t func, uint32_t addr, bool incr_addr, const void *src, uint32_t len) noexcept {
    return cmd53_xfer(true, func, addr, incr_addr, const_cast<uint8_t *>(static_cast<const uint8_t *>(src)),
                      len);
}

bool set_func_enable(uint8_t func, bool enable, uint32_t timeout_ms) noexcept {
    if (!g_host || !g_host->ready) return false;
    kpi_IOLockLock(g_host->lock);
    const bool ok = set_func_enable_locked(func, enable, timeout_ms);
    kpi_IOLockUnlock(g_host->lock);
    return ok;
}

bool set_func_block_size(uint8_t func, uint16_t block_size) noexcept {
    if (!g_host || !g_host->ready) return false;
    kpi_IOLockLock(g_host->lock);
    const bool ok = set_func_block_size_locked(func, block_size);
    kpi_IOLockUnlock(g_host->lock);
    return ok;
}

bool card_irq_pending() noexcept {
    if (!g_host || !g_host->ready) return false;
    return (g_host->mmio.rd32(kRegIntStatus) & 0x00000100u) != 0u;
}

} // namespace ravyn::sdio
