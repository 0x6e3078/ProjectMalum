#pragma once
/* Pure, host-testable Synopsys DesignWare dw_mmc (RK3588 SDMMC @ 0xFE2C0000) protocol helpers.
 *
 * Register map and bit definitions verified against:
 *   - ROCK 5B DTB (u-boot-inindev-v2025.10-rock5b.bin): /mmc@fe2c0000
 *     compatible = "rockchip,rk3588-dw-mshc", "rockchip,rk3288-dw-mshc"
 *     reg = <0x0 0xfe2c0000 0x0 0x4000>, fifo-depth = <0x100>, bus-width = <4>
 *   - Synopsys DesignWare Mobile Storage Host Databook (v2.70a+, FIFO @ +0x200)
 *   - SD Physical Layer Simplified Specification v3.01 (CSD v1.0 / v2.0, R2 136-bit response)
 */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::rk3588_dwmmc {

inline constexpr uint64_t kSdmmcPhys = 0xFE2C0000ULL;
inline constexpr size_t kSdmmcSize = 0x4000u;
inline constexpr uint64_t kBlockSize = 512ULL;
inline constexpr uint32_t kDefaultFifoDepth = 256u; /* DTB fifo-depth = 0x100 (256 x 32-bit words) */
inline constexpr uint32_t kMaxChunkBlocks = 128u;   /* 64 KiB per multi-block PIO burst */
inline constexpr uint32_t kIdClkDiv = 250u;         /* /500 -> <= 400 kHz for any CIU clock <= 200 MHz */

/* dw_mmc register offsets */
inline constexpr uint32_t kRegCtrl = 0x000u;
inline constexpr uint32_t kRegPwren = 0x004u;
inline constexpr uint32_t kRegClkDiv = 0x008u;
inline constexpr uint32_t kRegClkSrc = 0x00Cu;
inline constexpr uint32_t kRegClkEna = 0x010u;
inline constexpr uint32_t kRegTmout = 0x014u;
inline constexpr uint32_t kRegCType = 0x018u;
inline constexpr uint32_t kRegBlkSiz = 0x01Cu;
inline constexpr uint32_t kRegBytCnt = 0x020u;
inline constexpr uint32_t kRegIntMask = 0x024u;
inline constexpr uint32_t kRegCmdArg = 0x028u;
inline constexpr uint32_t kRegCmd = 0x02Cu;
inline constexpr uint32_t kRegResp0 = 0x030u;
inline constexpr uint32_t kRegResp1 = 0x034u;
inline constexpr uint32_t kRegResp2 = 0x038u;
inline constexpr uint32_t kRegResp3 = 0x03Cu;
inline constexpr uint32_t kRegRintSts = 0x044u;
inline constexpr uint32_t kRegStatus = 0x048u;
inline constexpr uint32_t kRegFifoTh = 0x04Cu;
inline constexpr uint32_t kRegCDetect = 0x050u;
inline constexpr uint32_t kRegVerId = 0x06Cu;
inline constexpr uint32_t kRegHCon = 0x070u;
inline constexpr uint32_t kRegUhsReg = 0x074u;
inline constexpr uint32_t kRegFifoData = 0x200u; /* DW_MCI_240A_DATA_OFFSET (VERID >= 0x240a) */

/* CTRL bits */
inline constexpr uint32_t kCtrlReset = 1u << 0;
inline constexpr uint32_t kCtrlFifoReset = 1u << 1;
inline constexpr uint32_t kCtrlDmaReset = 1u << 2;
inline constexpr uint32_t kCtrlIntEnable = 1u << 4;
inline constexpr uint32_t kCtrlDmaEnable = 1u << 5;
inline constexpr uint32_t kCtrlUseIdmac = 1u << 25;

/* CLKENA bits */
inline constexpr uint32_t kClkEnable = 1u << 0;
inline constexpr uint32_t kClkLowPower = 1u << 16;

/* CTYPE bits */
inline constexpr uint32_t kCType1Bit = 0u;
inline constexpr uint32_t kCType4Bit = 1u;

/* CMD bits */
inline constexpr uint32_t kCmdRespExp = 1u << 6;
inline constexpr uint32_t kCmdRespLong = 1u << 7;
inline constexpr uint32_t kCmdRespCrc = 1u << 8;
inline constexpr uint32_t kCmdDataExp = 1u << 9;
inline constexpr uint32_t kCmdDataWr = 1u << 10;
inline constexpr uint32_t kCmdSendStop = 1u << 12;
inline constexpr uint32_t kCmdPrvDatWait = 1u << 13;
inline constexpr uint32_t kCmdInit = 1u << 15;
inline constexpr uint32_t kCmdUpdClk = 1u << 21;
inline constexpr uint32_t kCmdUseHoldReg = 1u << 29;
inline constexpr uint32_t kCmdStart = 1u << 31;

/* RINTSTS bits */
inline constexpr uint32_t kIntRespErr = 1u << 1;
inline constexpr uint32_t kIntCmdDone = 1u << 2;
inline constexpr uint32_t kIntDataOver = 1u << 3;
inline constexpr uint32_t kIntTxdr = 1u << 4;
inline constexpr uint32_t kIntRxdr = 1u << 5;
inline constexpr uint32_t kIntRcrc = 1u << 6;
inline constexpr uint32_t kIntDcrc = 1u << 7;
inline constexpr uint32_t kIntRto = 1u << 8;
inline constexpr uint32_t kIntDrto = 1u << 9;
inline constexpr uint32_t kIntHto = 1u << 10;
inline constexpr uint32_t kIntFrun = 1u << 11;
inline constexpr uint32_t kIntHle = 1u << 12;
inline constexpr uint32_t kIntSbe = 1u << 13;
inline constexpr uint32_t kIntAcd = 1u << 14;
inline constexpr uint32_t kIntEbe = 1u << 15;

inline constexpr uint32_t kIntCmdErrMask = kIntRespErr | kIntRcrc | kIntRto | kIntHle;
inline constexpr uint32_t kIntDataErrMask = kIntDcrc | kIntDrto | kIntSbe | kIntEbe | kIntHle;

/* STATUS bits */
inline constexpr uint32_t kStatusDataBusy = 1u << 9;
inline constexpr uint32_t kStatusFifoCountShift = 17u;
inline constexpr uint32_t kStatusFifoCountMask = 0x1FFFu;

enum class RespType : uint8_t { None, R1, R1b, R2, R3, R6, R7 };

inline constexpr uint32_t encode_cmd(uint8_t index, RespType resp, bool data, bool write, bool auto_stop,
                                     bool init_seq) noexcept {
    uint32_t v = (static_cast<uint32_t>(index & 0x3Fu)) | kCmdUseHoldReg | kCmdStart;
    switch (resp) {
    case RespType::None:
        break;
    case RespType::R1:
    case RespType::R1b:
    case RespType::R6:
    case RespType::R7:
        v |= kCmdRespExp | kCmdRespCrc;
        break;
    case RespType::R2:
        v |= kCmdRespExp | kCmdRespLong | kCmdRespCrc;
        break;
    case RespType::R3:
        v |= kCmdRespExp;
        break;
    }
    if (data) {
        v |= kCmdDataExp | kCmdPrvDatWait;
        if (write) v |= kCmdDataWr;
        if (auto_stop) v |= kCmdSendStop;
    }
    if (init_seq) v |= kCmdInit;
    return v;
}

inline constexpr uint32_t fifo_count(uint32_t status_reg) noexcept {
    return (status_reg >> kStatusFifoCountShift) & kStatusFifoCountMask;
}

inline constexpr uint32_t hcon_data_width_bits(uint32_t hcon) noexcept {
    switch ((hcon >> 7) & 0x7u) {
    case 0u:
        return 16u;
    case 1u:
        return 32u;
    case 2u:
        return 64u;
    default:
        return 0u;
    }
}

inline constexpr uint32_t fifoth_value(uint32_t depth) noexcept {
    const uint32_t rx_wm = (depth >= 4u) ? ((depth / 2u) - 1u) : 1u;
    const uint32_t tx_wm = (depth >= 4u) ? (depth / 2u) : 1u;
    /* MSize = 2 (8-word burst), RX_WMARK = depth/2 - 1, TX_WMARK = depth/2 */
    return (2u << 28) | ((rx_wm & 0xFFFu) << 16) | (tx_wm & 0xFFFu);
}

/* Convert dw_mmc's full 128-bit R2 response (RESP0..3, with CRC7+stop in RESP0[7:0])
 * to SDHCI's 120-bit R2 layout expected by ravyn::sd::decode_sdhci_cid(). */
inline void dwmmc_r2_to_sdhci(const uint32_t in[4], uint32_t out[4]) noexcept {
    out[0] = (in[0] >> 8) | (in[1] << 24);
    out[1] = (in[1] >> 8) | (in[2] << 24);
    out[2] = (in[2] >> 8) | (in[3] << 24);
    out[3] = (in[3] >> 8);
}

/* Decode SD CSD (v1.0 or v2.0) from dw_mmc's raw RESP0..3 (bits [31:0]..[127:96]).
 * Returns total 512-byte sector count, or 0 if CSD structure is unsupported/invalid. */
inline uint64_t decode_csd_blocks(const uint32_t resp[4]) noexcept {
    if (!resp) return 0ULL;
    const uint32_t r3 = resp[3]; /* CSD[127:96] */
    const uint32_t r2 = resp[2]; /* CSD[95:64]  */
    const uint32_t r1 = resp[1]; /* CSD[63:32]  */
    const uint32_t csd_struct = (r3 >> 30) & 0x3u;

    if (csd_struct == 1u) {
        /* CSD Version 2.0 (SDHC/SDXC): C_SIZE = CSD[69:48] -> (r2[5:0] << 16) | r1[31:16].
         * Capacity = (C_SIZE + 1) * 512 KiB = (C_SIZE + 1) * 1024 blocks of 512 B. */
        const uint64_t c_size = (static_cast<uint64_t>(r2 & 0x3Fu) << 16) | ((r1 >> 16) & 0xFFFFu);
        return (c_size + 1ULL) * 1024ULL;
    }
    if (csd_struct == 0u) {
        /* CSD Version 1.0 (SDSC):
         *   READ_BL_LEN = CSD[83:80] = (r2 >> 16) & 0xF
         *   C_SIZE      = CSD[73:62] = ((r2 & 0x3FF) << 2) | (r1 >> 30)
         *   C_SIZE_MULT = CSD[49:47] = (r1 >> 15) & 0x7 */
        const uint32_t read_bl_len = (r2 >> 16) & 0xFu;
        if (read_bl_len < 9u || read_bl_len > 11u) return 0ULL;
        const uint64_t c_size = (static_cast<uint64_t>(r2 & 0x3FFu) << 2) | ((r1 >> 30) & 0x3u);
        const uint32_t c_size_mult = (r1 >> 15) & 0x7u;
        const uint64_t mult = 1ULL << (c_size_mult + 2u);
        const uint64_t block_len = 1ULL << read_bl_len;
        const uint64_t bytes = (c_size + 1ULL) * mult * block_len;
        return bytes / kBlockSize;
    }
    return 0ULL;
}

inline constexpr bool validate_io_range(uint64_t block, uint64_t count, uint64_t total_blocks,
                                        uint64_t buf_len) noexcept {
    if (count == 0ULL || total_blocks == 0ULL) return false;
    if (block >= total_blocks || count > total_blocks - block) return false;
    if (count > (UINT64_MAX / kBlockSize)) return false;
    return buf_len >= count * kBlockSize;
}

} // namespace ravyn::rk3588_dwmmc
