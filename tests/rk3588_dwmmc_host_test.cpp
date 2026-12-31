// SPDX-License-Identifier: MIT
/* Host unit tests for drivers/experimental/rk3588/rk3588_dwmmc_proto.hpp.
 * Uses always-active runtime checks (never NDEBUG-stripped assert()).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rk3588_dwmmc_proto.hpp"
#include "rk3588_power_proto.hpp"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

int main() {
    using namespace malum::rk3588_dwmmc;

    /* 1. Command encoding */
    const uint32_t cmd0 = encode_cmd(0u, RespType::None, false, false, false, true);
    CHECK((cmd0 & 0x3Fu) == 0u && (cmd0 & kCmdStart) != 0u && (cmd0 & kCmdInit) != 0u);
    CHECK((cmd0 & kCmdRespExp) == 0u && (cmd0 & kCmdDataExp) == 0u);

    const uint32_t cmd18 = encode_cmd(18u, RespType::R1, true, false, true, false);
    CHECK((cmd18 & 0x3Fu) == 18u);
    CHECK((cmd18 & (kCmdRespExp | kCmdRespCrc | kCmdDataExp | kCmdPrvDatWait | kCmdSendStop)) ==
          (kCmdRespExp | kCmdRespCrc | kCmdDataExp | kCmdPrvDatWait | kCmdSendStop));
    CHECK((cmd18 & kCmdDataWr) == 0u);

    const uint32_t cmd25 = encode_cmd(25u, RespType::R1, true, true, true, false);
    CHECK((cmd25 & kCmdDataWr) != 0u && (cmd25 & kCmdSendStop) != 0u);

    const uint32_t acmd41 = encode_cmd(41u, RespType::R3, false, false, false, false);
    CHECK((acmd41 & kCmdRespExp) != 0u && (acmd41 & kCmdRespCrc) == 0u);

    const uint32_t cmd2 = encode_cmd(2u, RespType::R2, false, false, false, false);
    CHECK((cmd2 & (kCmdRespExp | kCmdRespLong | kCmdRespCrc)) == (kCmdRespExp | kCmdRespLong | kCmdRespCrc));

    const uint32_t cmd12 = encode_cmd(12u, RespType::R1b, false, false, false, false, true);
    CHECK((cmd12 & 0x3Fu) == 12u);
    CHECK((cmd12 & kCmdStopAbort) != 0u);
    CHECK((cmd12 & kCmdPrvDatWait) == 0u);

    /* 1b. Data error interrupt mask includes FIFO overrun (FRUN) and host timeout (HTO) */
    CHECK((kIntDataErrMask & kIntHto) != 0u);
    CHECK((kIntDataErrMask & kIntFrun) != 0u);

    /* 1c. SD v3.01 Table 4-42 R1 error detection + last-block Auto-CMD12 OUT_OF_RANGE rule */
    const uint32_t r1_tran_ready = kR1ReadyForData | (kR1StateTran << kR1StateShift);
    CHECK(r1_error_bits(r1_tran_ready, false) == 0u);
    CHECK(r1_error_bits(r1_tran_ready | (1u << 26), false) == (1u << 26)); /* WP_VIOLATION */
    CHECK(r1_error_bits(r1_tran_ready | (1u << 20), false) == (1u << 20)); /* CC_ERROR */
    CHECK(r1_error_bits(r1_tran_ready | (1u << 19), false) == (1u << 19)); /* ERROR */
    CHECK(r1_error_bits(r1_tran_ready | (1u << 23), false) == (1u << 23)); /* COM_CRC_ERROR */
    CHECK(r1_error_bits(r1_tran_ready | (1u << 22), false) == (1u << 22)); /* ILLEGAL_COMMAND */
    CHECK(r1_error_bits(r1_tran_ready | (1u << 3), false) == (1u << 3));   /* AKE_SEQ_ERROR */
    CHECK(r1_error_bits(r1_tran_ready | kR1OutOfRange, false) == kR1OutOfRange);
    CHECK(r1_error_bits(r1_tran_ready | kR1OutOfRange, true) == 0u);
    CHECK(r1_error_bits(r1_tran_ready | kR1OutOfRange | (1u << 20), true) == (1u << 20));
    CHECK(is_last_block_read(false, 90ULL, 10u, 100ULL));
    CHECK(!is_last_block_read(true, 90ULL, 10u, 100ULL));  /* writes never ignore OUT_OF_RANGE */
    CHECK(!is_last_block_read(false, 80ULL, 10u, 100ULL)); /* read not ending at last block */

    /* 2. HCON FIFO width, FIFO count, FIFOTH */
    CHECK(hcon_data_width_bits(0u << 7) == 16u);
    CHECK(hcon_data_width_bits(1u << 7) == 32u);
    CHECK(hcon_data_width_bits(2u << 7) == 64u);
    CHECK(hcon_data_width_bits(3u << 7) == 0u);
    CHECK(fifo_count(128u << kStatusFifoCountShift) == 128u);
    CHECK(fifoth_value(256u) == ((127u << 16) | 128u));

    /* 3. Direct 128-bit dw_mmc R2 CID decode (SD Spec v3.01 §5.2) */
    {
        /* Samsung MID=0x1B, OID="SM", PNM="EC2QT", PRV=0x30 (3.0) */
        const uint32_t cid[4] = {
            0x00012301u,
            0x30123456u,
            (static_cast<uint32_t>('C') << 24) | (static_cast<uint32_t>('2') << 16) |
                (static_cast<uint32_t>('Q') << 8) | static_cast<uint32_t>('T'),
            (0x1Bu << 24) | (static_cast<uint32_t>('S') << 16) | (static_cast<uint32_t>('M') << 8) |
                static_cast<uint32_t>('E'),
        };
        const CardIdentity id = decode_cid(cid, true);
        CHECK(id.valid);
        CHECK(id.mid == 0x1Bu);
        CHECK(strcmp(id.oid, "SM") == 0);
        CHECK(strcmp(id.pnm, "EC2QT") == 0);
        CHECK(strcmp(id.vendor, "Samsung") == 0);
        CHECK(strcmp(id.product, "EC2QT SDHC/SDXC") == 0);
        CHECK(strcmp(id.revision, "3.0") == 0);
    }
    {
        /* Unknown MID=0x9F with SDSC card */
        const uint32_t cid[4] = {
            0x00000001u,
            0x12000000u,
            (static_cast<uint32_t>('B') << 24) | (static_cast<uint32_t>('C') << 16) |
                (static_cast<uint32_t>(' ') << 8) | static_cast<uint32_t>(' '),
            (0x9Fu << 24) | (static_cast<uint32_t>('X') << 16) | (static_cast<uint32_t>('Y') << 8) |
                static_cast<uint32_t>('A'),
        };
        const CardIdentity id = decode_cid(cid, false);
        CHECK(id.valid);
        CHECK(strcmp(id.vendor, "SD MID 0x9f") == 0);
        CHECK(strcmp(id.product, "ABC SD") == 0);
        CHECK(strcmp(id.revision, "1.2") == 0);
    }
    {
        /* All-zero CID falls back cleanly to Rockchip defaults */
        const uint32_t zero_cid[4] = {0u, 0u, 0u, 0u};
        const CardIdentity id = decode_cid(zero_cid, true);
        CHECK(!id.valid);
        CHECK(strcmp(id.vendor, "Rockchip") == 0);
        CHECK(strcmp(id.product, "RK3588 SDMMC microSD") == 0);
    }

    /* 4. CSD v2.0 (SDHC/SDXC) & CSD v1.0 (SDSC) capacity decode */
    {
        /* CSD v2.0: C_SIZE = 0x3B9AF (128 GiB-class: (244143+1)*1024 = 250003456 sectors) */
        const uint32_t c_size = 0x3B9AFu;
        const uint32_t csd[4] = {0u, (c_size & 0xFFFFu) << 16, (c_size >> 16) & 0x3Fu, 1u << 30};
        CHECK(decode_csd_blocks(csd) == (static_cast<uint64_t>(c_size) + 1ULL) * 1024ULL);
    }
    {
        /* CSD v1.0: READ_BL_LEN=9 (512B), C_SIZE=3999, C_SIZE_MULT=7 (mult=512) -> 4000*512 = 2048000 blocks */
        const uint32_t c_size = 3999u;
        const uint32_t csd[4] = {
            0u,
            ((c_size & 0x3u) << 30) | (7u << 15),
            (9u << 16) | ((c_size >> 2) & 0x3FFu),
            0u,
        };
        CHECK(decode_csd_blocks(csd) == 2048000ULL);
    }
    {
        /* Invalid READ_BL_LEN (12) and unsupported CSD_STRUCTURE (2) return 0 */
        const uint32_t bad_bl[4] = {0u, 0u, 12u << 16, 0u};
        const uint32_t bad_ver[4] = {0u, 0u, 0u, 2u << 30};
        CHECK(decode_csd_blocks(bad_bl) == 0ULL);
        CHECK(decode_csd_blocks(bad_ver) == 0ULL);
        CHECK(decode_csd_blocks(nullptr) == 0ULL);
    }

    /* 5. I/O range & overflow validation */
    CHECK(validate_io_range(0ULL, 1ULL, 100ULL, 512ULL));
    CHECK(validate_io_range(90ULL, 10ULL, 100ULL, 5120ULL));
    CHECK(!validate_io_range(0ULL, 0ULL, 100ULL, 512ULL));
    CHECK(!validate_io_range(100ULL, 1ULL, 100ULL, 512ULL));
    CHECK(!validate_io_range(95ULL, 6ULL, 100ULL, 4096ULL));
    CHECK(!validate_io_range(0ULL, 2ULL, 100ULL, 512ULL)); /* buffer too small */
    CHECK(!validate_io_range(UINT64_MAX - 1ULL, 2ULL, UINT64_MAX, UINT64_MAX));
    CHECK(!validate_io_range(0ULL, (UINT64_MAX / kBlockSize) + 1ULL, UINT64_MAX, UINT64_MAX));

    /* 6. Recovery R1 tran-state & clear-on-read ILLEGAL_COMMAND helpers */
    CHECK(is_card_ready_tran(r1_tran_ready));
    CHECK(!is_card_ready_tran(r1_tran_ready | kR1IllegalCommand));
    CHECK(!is_card_ready_tran(kR1StateTran << kR1StateShift));           /* missing READY_FOR_DATA */
    CHECK(!is_card_ready_tran((5u << kR1StateShift) | kR1ReadyForData)); /* data state, not tran */
    CHECK(is_r1_illegal_cmd_only(r1_tran_ready | kR1IllegalCommand));
    CHECK(!is_r1_illegal_cmd_only(r1_tran_ready));
    CHECK(!is_r1_illegal_cmd_only(r1_tran_ready | kR1IllegalCommand | (1u << 26))); /* WP_VIOLATION too */

    /* 7. PMU PD_SDIO reachability check (PMU_BISR_STS4 bit 26) */
    CHECK(malum::rk3588_power::reachable(malum::rk3588_power::kSdio, malum::rk3588_power::kRepairSdio, 0u));
    CHECK(!malum::rk3588_power::reachable(malum::rk3588_power::kSdio, 0u, 0u));
    CHECK(!malum::rk3588_power::reachable(malum::rk3588_power::kSdio, ~malum::rk3588_power::kRepairSdio, 0u));

    return 0;
}
