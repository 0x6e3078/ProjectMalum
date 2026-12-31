// SPDX-License-Identifier: MIT
#pragma once
/* Pure, host-testable Synopsys DesignWare dw_mmc (RK3588 SDMMC @ 0xFE2C0000) protocol helpers.
 *
 * Register map and bit definitions verified against:
 *   - Rockchip RK3588 Technical Reference Manual (SDMMC @ 0xFE2C0000, size 0x4000, 4-bit bus)
 *   - Synopsys DesignWare Mobile Storage Host Databook (v2.70a+, FIFO @ +0x200)
 *   - SD Physical Layer Simplified Specification v3.01 (CID §5.2, CSD v1.0/v2.0 §5.3)
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::rk3588_dwmmc {

inline constexpr uint64_t kSdmmcPhys = 0xFE2C0000ULL;
inline constexpr size_t kSdmmcSize = 0x4000u;
inline constexpr uint64_t kBlockSize = 512ULL;
inline constexpr uint32_t kDefaultFifoDepth = 256u; /* 256 FIFO entries */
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
inline constexpr uint32_t kRegFifoData = 0x200u; /* SDMMC_FIFO (RK3588 TRM Part 2, SDMMC) */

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
inline constexpr uint32_t kCmdStopAbort = 1u << 14;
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
inline constexpr uint32_t kIntDataErrMask =
    kIntDcrc | kIntDrto | kIntHto | kIntFrun | kIntSbe | kIntEbe | kIntHle;

/* SD Physical Layer Simplified Specification v3.01 Table 4-42: R1 Card Status. */
inline constexpr uint32_t kR1OutOfRange = 1u << 31;
inline constexpr uint32_t kR1IllegalCommand = 1u << 22;
inline constexpr uint32_t kR1ReadyForData = 1u << 8;
inline constexpr uint32_t kR1StateShift = 9u;
inline constexpr uint32_t kR1StateMask = 0xFu;
inline constexpr uint32_t kR1StateTran = 4u;
/* OUT_OF_RANGE[31], ADDRESS_ERROR[30], BLOCK_LEN_ERROR[29], ERASE_SEQ_ERROR[28],
 * ERASE_PARAM[27], WP_VIOLATION[26], LOCK_UNLOCK_FAILED[24], COM_CRC_ERROR[23],
 * ILLEGAL_COMMAND[22], CARD_ECC_FAILED[21], CC_ERROR[20], ERROR[19],
 * CSD_OVERWRITE[16], AKE_SEQ_ERROR[3]. */
inline constexpr uint32_t kR1ErrorMask = 0xFDF90008u;

/* STATUS bits */
inline constexpr uint32_t kStatusDataBusy = 1u << 9;
inline constexpr uint32_t kStatusFifoCountShift = 17u;
inline constexpr uint32_t kStatusFifoCountMask = 0x1FFFu;

enum class RespType : uint8_t { None, R1, R1b, R2, R3, R6, R7 };

struct CardIdentity {
    bool valid;
    uint8_t mid;
    char oid[3];
    char pnm[6];
    uint8_t prv_major;
    uint8_t prv_minor;
    char vendor[24];
    char product[32];
    char revision[8];
};

namespace detail {
inline void copy_str(char *dst, size_t cap, const char *src) noexcept {
    if (!cap) return;
    size_t i = 0u;
    while (src && src[i] && i + 1u < cap) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

inline void append_str(char *dst, size_t cap, const char *src) noexcept {
    if (!cap) return;
    size_t len = 0u;
    while (len < cap && dst[len])
        ++len;
    size_t i = 0u;
    while (src && src[i] && len + 1u < cap) {
        dst[len++] = src[i++];
    }
    if (len < cap) dst[len] = '\0';
}

inline constexpr bool is_printable_ascii(uint8_t ch) noexcept {
    return ch >= 0x20u && ch <= 0x7Eu;
}

inline constexpr char hex_digit(uint8_t nib) noexcept {
    nib &= 0xFu;
    return static_cast<char>(nib < 10u ? ('0' + nib) : ('a' + (nib - 10u)));
}

inline const char *mid_vendor_name(uint8_t mid) noexcept {
    switch (mid) {
    case 0x01u:
        return "Panasonic";
    case 0x02u:
        return "Toshiba/Kioxia";
    case 0x03u:
        return "SanDisk";
    case 0x1Bu:
        return "Samsung";
    case 0x27u:
        return "Phison";
    case 0x28u:
        return "Lexar";
    case 0x41u:
        return "Kingston";
    case 0x74u:
        return "Transcend";
    case 0x82u:
        return "Sony";
    default:
        return nullptr;
    }
}
} // namespace detail

inline constexpr uint32_t encode_cmd(uint8_t index, RespType resp, bool data, bool write, bool auto_stop,
                                     bool init_seq, bool stop_abort = false) noexcept {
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
    if (stop_abort) v |= kCmdStopAbort;
    if (init_seq) v |= kCmdInit;
    return v;
}

inline constexpr uint32_t r1_error_bits(uint32_t resp, bool allow_out_of_range = false) noexcept {
    const uint32_t mask = allow_out_of_range ? (kR1ErrorMask & ~kR1OutOfRange) : kR1ErrorMask;
    return resp & mask;
}

inline constexpr bool is_card_ready_tran(uint32_t r1) noexcept {
    const uint32_t state = (r1 >> kR1StateShift) & kR1StateMask;
    return r1_error_bits(r1, false) == 0u && (r1 & kR1ReadyForData) != 0u && state == kR1StateTran;
}

inline constexpr bool is_r1_illegal_cmd_only(uint32_t r1) noexcept {
    return r1_error_bits(r1, false) == kR1IllegalCommand;
}

inline constexpr bool is_last_block_read(bool is_write, uint64_t lba, uint32_t blocks,
                                         uint64_t total_blocks) noexcept {
    return !is_write && blocks > 0u && total_blocks > 0ULL && lba <= total_blocks &&
           static_cast<uint64_t>(blocks) == (total_blocks - lba);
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
    /* SDMMC_FIFOTH (RK3588 TRM Part 2): RX_WMARK = depth/2 - 1, TX_WMARK = depth/2; PIO mode leaves DMA MTS=0. */
    return ((rx_wm & 0xFFFu) << 16) | (tx_wm & 0xFFFu);
}

/* Decode SD CID (SD Physical Layer Spec v3.01 §5.2) directly from dw_mmc's 128-bit R2 response:
 *   resp[3] = CID[127:96] (MID[127:120], OID[119:104], PNM[103:96])
 *   resp[2] = CID[95:64]  (PNM[95:64])
 *   resp[1] = CID[63:32]  (PRV[63:56], PSN[55:32])
 *   resp[0] = CID[31:0]   (PSN[31:24], MDT[19:8], CRC7+stop[7:0])
 */
inline CardIdentity decode_cid(const uint32_t resp[4], bool sdhc) noexcept {
    CardIdentity out{};
    detail::copy_str(out.vendor, sizeof(out.vendor), "Rockchip");
    detail::copy_str(out.product, sizeof(out.product), "RK3588 SDMMC microSD");
    detail::copy_str(out.revision, sizeof(out.revision), "1.0");

    if (!resp) return out;
    const uint32_t r3 = resp[3];
    const uint32_t r2 = resp[2];
    const uint32_t r1 = resp[1];
    if ((r3 | r2 | r1 | resp[0]) == 0u) return out;

    out.mid = static_cast<uint8_t>((r3 >> 24) & 0xFFu);
    const uint8_t oid0 = static_cast<uint8_t>((r3 >> 16) & 0xFFu);
    const uint8_t oid1 = static_cast<uint8_t>((r3 >> 8) & 0xFFu);
    out.oid[0] = detail::is_printable_ascii(oid0) ? static_cast<char>(oid0) : ' ';
    out.oid[1] = detail::is_printable_ascii(oid1) ? static_cast<char>(oid1) : ' ';
    out.oid[2] = '\0';

    const uint8_t raw_pnm[5] = {
        static_cast<uint8_t>(r3 & 0xFFu),         static_cast<uint8_t>((r2 >> 24) & 0xFFu),
        static_cast<uint8_t>((r2 >> 16) & 0xFFu), static_cast<uint8_t>((r2 >> 8) & 0xFFu),
        static_cast<uint8_t>(r2 & 0xFFu),
    };
    size_t pnm_end = 5u;
    while (pnm_end > 0u && (raw_pnm[pnm_end - 1u] == ' ' || raw_pnm[pnm_end - 1u] == 0u))
        --pnm_end;
    bool pnm_ok = pnm_end > 0u;
    for (size_t i = 0u; i < pnm_end; ++i) {
        if (!detail::is_printable_ascii(raw_pnm[i])) {
            pnm_ok = false;
            break;
        }
        out.pnm[i] = static_cast<char>(raw_pnm[i]);
    }
    out.pnm[pnm_ok ? pnm_end : 0u] = '\0';

    const uint8_t prv = static_cast<uint8_t>((r1 >> 24) & 0xFFu);
    out.prv_major = static_cast<uint8_t>((prv >> 4) & 0xFu);
    out.prv_minor = static_cast<uint8_t>(prv & 0xFu);

    if (const char *known = detail::mid_vendor_name(out.mid)) {
        detail::copy_str(out.vendor, sizeof(out.vendor), known);
    } else if (out.mid != 0u) {
        char buf[16] = "SD MID 0x";
        buf[9] = detail::hex_digit(static_cast<uint8_t>(out.mid >> 4));
        buf[10] = detail::hex_digit(out.mid);
        buf[11] = '\0';
        detail::copy_str(out.vendor, sizeof(out.vendor), buf);
    }

    if (pnm_ok) {
        detail::copy_str(out.product, sizeof(out.product), out.pnm);
        detail::append_str(out.product, sizeof(out.product), sdhc ? " SDHC/SDXC" : " SD");
    }

    if (out.prv_major < 10u && out.prv_minor < 10u) {
        out.revision[0] = static_cast<char>('0' + out.prv_major);
        out.revision[1] = '.';
        out.revision[2] = static_cast<char>('0' + out.prv_minor);
        out.revision[3] = '\0';
    }

    out.valid = (out.mid != 0u || pnm_ok);
    return out;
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

} // namespace malum::rk3588_dwmmc
