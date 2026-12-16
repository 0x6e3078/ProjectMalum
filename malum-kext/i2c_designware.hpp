#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include <stdint.h>

// Freestanding Synopsys DesignWare I2C polling master definitions.
namespace ravyn::i2c {
inline constexpr uint32_t kDwIcCon = 0x00u;
inline constexpr uint32_t kDwIcTar = 0x04u;
inline constexpr uint32_t kDwIcDataCmd = 0x10u;
inline constexpr uint32_t kDwIcSsSclHcnt = 0x14u;
inline constexpr uint32_t kDwIcSsSclLcnt = 0x18u;
inline constexpr uint32_t kDwIcFsSclHcnt = 0x1cu;
inline constexpr uint32_t kDwIcFsSclLcnt = 0x20u;
inline constexpr uint32_t kDwIcIntrStat = 0x2cu;
inline constexpr uint32_t kDwIcIntrMask = 0x30u;
inline constexpr uint32_t kDwIcRawIntrStat = 0x34u;
inline constexpr uint32_t kDwIcClrIntr = 0x40u;
inline constexpr uint32_t kDwIcClrTxAbrt = 0x54u;
inline constexpr uint32_t kDwIcEnable = 0x6cu;
inline constexpr uint32_t kDwIcStatus = 0x70u;
inline constexpr uint32_t kDwIcTxflr = 0x74u;
inline constexpr uint32_t kDwIcRxflr = 0x78u;
inline constexpr uint32_t kDwIcSdaHold = 0x7cu;
inline constexpr uint32_t kDwIcTxAbrtSource = 0x80u;
inline constexpr uint32_t kDwIcEnableStatus = 0x9cu;
inline constexpr uint32_t kDwIcFsSpklen = 0xa0u;

/* DW_IC_CON bits */
inline constexpr uint32_t kDwConMaster = 1u << 0;
inline constexpr uint32_t kDwConSpeedStd = 1u << 1;  /* 100 kHz */
inline constexpr uint32_t kDwConSpeedFast = 2u << 1; /* 400 kHz */
inline constexpr uint32_t kDwConRestartEn = 1u << 5;
inline constexpr uint32_t kDwConSlaveDisable = 1u << 6;

/* DW_IC_DATA_CMD bits */
inline constexpr uint32_t kDwCmdRead = 1u << 8;
inline constexpr uint32_t kDwCmdStop = 1u << 9;
inline constexpr uint32_t kDwCmdRestart = 1u << 10;

/* DW_IC_STATUS bits */
inline constexpr uint32_t kDwStatusActivity = 1u << 0;
inline constexpr uint32_t kDwStatusTfnf = 1u << 1;   /* TX FIFO not full */
inline constexpr uint32_t kDwStatusTfe = 1u << 2;    /* TX FIFO empty */
inline constexpr uint32_t kDwStatusRfne = 1u << 3;   /* RX FIFO not empty */
inline constexpr uint32_t kDwStatusMstAct = 1u << 5; /* Master FSM active */

/* DW_IC_RAW_INTR_STAT bits */
inline constexpr uint32_t kDwIntrTxAbrt = 1u << 6;
inline constexpr uint32_t kDwIntrStopDet = 1u << 9;

struct DwI2cSclTiming {
    uint32_t hcnt;
    uint32_t lcnt;
    uint32_t spklen;
    uint32_t sda_hold;
};

/* Compute conservative DW-I2C SCL high/low counts from ic_clk_hz and bus_hz. */
inline constexpr DwI2cSclTiming compute_dw_i2c_timing(uint32_t ic_clk_hz, bool fast_mode) noexcept {
    /* Standard mode (100 kHz): tHIGH >= 4.0 us, tLOW >= 4.7 us -> 43%/57% split.
     * Fast mode (400 kHz):     tHIGH >= 0.6 us, tLOW >= 1.3 us -> 36%/64% split.
     * Subtract DW internal sync + spike filter overhead (spklen + 7 for HCNT, 1 for LCNT). */
    const uint32_t bus_hz = fast_mode ? 400000u : 100000u;
    const uint32_t period = (ic_clk_hz + bus_hz - 1u) / bus_hz;
    const uint32_t spklen = (ic_clk_hz >= 100000000u) ? 10u : 2u;
    const uint32_t raw_h = fast_mode ? ((period * 36u) / 100u) : ((period * 43u) / 100u);
    const uint32_t raw_l = period - raw_h;
    const uint32_t hcnt = (raw_h > (spklen + 7u)) ? (raw_h - (spklen + 7u)) : 6u;
    const uint32_t lcnt = (raw_l > 1u) ? (raw_l - 1u) : 8u;
    const uint32_t sda_hold = ic_clk_hz / 3333333u; /* ~300 ns hold time */
    return {hcnt, lcnt, spklen, (sda_hold > 0u) ? sda_hold : 1u};
}

} // namespace ravyn::i2c
