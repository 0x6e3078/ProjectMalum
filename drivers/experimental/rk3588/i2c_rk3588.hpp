/* SPDX-License-Identifier: MIT */
#pragma once
/* RK3588 I2C6 polling master driver for a single 7-bit 0x51 chip at 100 kHz.
 * Freestanding C++20, no allocation, no exceptions. One caller at a time. */

#include <stdint.h>

namespace malum::i2c {

/* Physical base addresses (TRM Part 1 Table 1-1 pp.17-19, CRU p.29). I2C6 is in ALIVE(PD_BUS) (p.1097). */
inline constexpr uint32_t kI2c6Phys = 0xFEC80000u;    /* p.19 */
inline constexpr uint32_t kPmu2IocPhys = 0xFD5F4000u; /* p.17: PMU2_IOC (GPIO0_B4..D7 route select) */
inline constexpr uint32_t kBusIocPhys = 0xFD5F8000u;  /* p.17 */
inline constexpr uint32_t kCruPhys = 0xFD7C0000u;     /* p.18, p.29 */

/* BUS_IOC: GPIO4_B0 = I2C6_SDA_M3, GPIO4_B1 = I2C6_SCL_M3 (pp.984, 1003-1004, 1506; Orange Pi 5). */
inline constexpr uint32_t kBusIocGpio4BL = 0x0088u; /* p.984, p.1003: BUS_IOC_GPIO4B_IOMUX_SEL_L */
inline constexpr uint32_t kI2c6PinMask = 0x00FFu;   /* p.1004: gpio4b1_sel[7:4], gpio4b0_sel[3:0] */
inline constexpr uint32_t kI2c6PinVal = 0x0099u;    /* p.1004, p.1506: 4'h9 for SCL_M3 and SDA_M3 */

/* PMU2_IOC + BUS_IOC: GPIO0_C7 = I2C6_SDA_M0, GPIO0_D0 = I2C6_SCL_M0 (Radxa ROCK 5B).
 * GPIO0_C4..D7 require PMU2_IOC=4'h8 (route to BUS_IOC) and BUS_IOC=4'h9 (I2C6_M0). */
inline constexpr uint32_t kPmu2IocGpio0CH = 0x0008u; /* PMU2_IOC_GPIO0C_IOMUX_SEL_H */
inline constexpr uint32_t kPmu2IocGpio0DL = 0x000Cu; /* PMU2_IOC_GPIO0D_IOMUX_SEL_L */
inline constexpr uint32_t kBusIocGpio0CH = 0x0014u;  /* BUS_IOC_GPIO0C_IOMUX_SEL_H */
inline constexpr uint32_t kBusIocGpio0DL = 0x0018u;  /* BUS_IOC_GPIO0D_IOMUX_SEL_L */
inline constexpr uint32_t kGpio0C7Mask = 0xF000u;    /* gpio0c7_sel[15:12] */
inline constexpr uint32_t kGpio0D0Mask = 0x000Fu;    /* gpio0d0_sel[3:0] */
inline constexpr uint32_t kPmu2ToBusC7 = 0x8000u;    /* 4'h8 -> BUS_IOC */
inline constexpr uint32_t kPmu2ToBusD0 = 0x0008u;    /* 4'h8 -> BUS_IOC */
inline constexpr uint32_t kI2c6M0SdaVal = 0x9000u;   /* 4'h9 -> I2C6_SDA_M0 */
inline constexpr uint32_t kI2c6M0SclVal = 0x0009u;   /* 4'h9 -> I2C6_SCL_M0 */

/* CRU registers and bits for I2C6 (pp.72-73, 119-120, 172-173). */
inline constexpr uint32_t kCruClkselCon38 = 0x0398u;   /* p.72 */
inline constexpr uint32_t kCruGateCon10 = 0x0828u;     /* p.119 */
inline constexpr uint32_t kCruGateCon11 = 0x082Cu;     /* p.120 */
inline constexpr uint32_t kCruSoftrstCon10 = 0x0A28u;  /* p.172 */
inline constexpr uint32_t kCruSoftrstCon11 = 0x0A2Cu;  /* p.172 */
inline constexpr uint32_t kClkI2c6SelBit = 1u << 11;   /* p.73: 0=clk_matrix_200m_src */
inline constexpr uint32_t kPclkI2c6GateBit = 1u << 13; /* p.119: 0=enable, 1=disable */
inline constexpr uint32_t kClkI2c6GateBit = 1u << 5;   /* p.120: 0=enable, 1=disable */
inline constexpr uint32_t kPresetnI2c6Bit = 1u << 13;  /* p.172: 1=reset, 0=release */
inline constexpr uint32_t kResetnI2c6Bit = 1u << 5;    /* p.173: 1=reset, 0=release */

/* RKI2C registers (TRM Chapter 21, pp.1495-1502). */
inline constexpr uint32_t kCon = 0x0000u;      /* p.1495: RKI2C_CON */
inline constexpr uint32_t kClkDiv = 0x0004u;   /* p.1496: RKI2C_CLKDIV */
inline constexpr uint32_t kMrxAddr = 0x0008u;  /* p.1496: RKI2C_MRXADDR */
inline constexpr uint32_t kMrxRAddr = 0x000Cu; /* p.1497: RKI2C_MRXRADDR */
inline constexpr uint32_t kMtxCnt = 0x0010u;   /* p.1497: RKI2C_MTXCNT */
inline constexpr uint32_t kMrxCnt = 0x0014u;   /* p.1497: RKI2C_MRXCNT */
inline constexpr uint32_t kIen = 0x0018u;      /* p.1497: RKI2C_IEN */
inline constexpr uint32_t kIpd = 0x001Cu;      /* p.1498: RKI2C_IPD */
inline constexpr uint32_t kTxData0 = 0x0100u;  /* p.1499: RKI2C_TXDATA0 */
inline constexpr uint32_t kRxData0 = 0x0200u;  /* p.1500: RKI2C_RXDATA0 */
inline constexpr uint32_t kDbgCtrl = 0x0224u;  /* p.1502: RKI2C_DBGCTRL */
inline constexpr uint32_t kCon1 = 0x0228u;     /* p.1502: RKI2C_CON1 */

/* RKI2C_CON fields (p.1496; mode is [2:1], not [1:0] as misprinted in Figs. 21-6..21-8 pp.1508-1510). */
inline constexpr uint32_t kConEn = 1u << 0;      /* p.1496: i2c_en */
inline constexpr uint32_t kConModeTx = 0u << 1;  /* p.1496: transmit only */
inline constexpr uint32_t kConModeMix = 1u << 1; /* p.1496: addr+reg -> restart -> addr -> rx */
inline constexpr uint32_t kConStart = 1u << 3;   /* p.1496: start */
inline constexpr uint32_t kConStop = 1u << 4;    /* p.1496: stop */
inline constexpr uint32_t kConAckNak = 1u << 5;  /* p.1496: NAK last RX byte */
inline constexpr uint32_t kConAct2Nak = 1u << 6; /* p.1496: stop transaction on NAK */

inline constexpr uint32_t kAddrLowVld = 1u << 24; /* p.1497: addlvld / sraddlvld */

/* RKI2C_IPD bits (pp.1498-1499, W1C). */
inline constexpr uint32_t kIpdMbtf = 1u << 2;  /* p.1499: MTXCNT complete */
inline constexpr uint32_t kIpdMbrf = 1u << 3;  /* p.1499: MRXCNT complete */
inline constexpr uint32_t kIpdStart = 1u << 4; /* p.1498: START complete */
inline constexpr uint32_t kIpdStop = 1u << 5;  /* p.1498: STOP complete */
inline constexpr uint32_t kIpdNak = 1u << 6;   /* p.1498: NAK received */
inline constexpr uint32_t kIpdAll = 0xFFu;     /* pp.1498-1499: bits [7:0] */

inline constexpr uint8_t kSlaveAddr = 0x51u;
/* p.1492, p.1496: SCL = clk_i2c / (8 * (CLKDIVH + 1 + CLKDIVL + 1)); 200 MHz / (8 * 250) = 100 kHz. */
inline constexpr uint32_t kClkDiv100k = (124u << 16) | 124u;

inline constexpr uint32_t masked(uint32_t mask, uint32_t value) noexcept {
    return ((mask & 0xFFFFu) << 16) | (value & mask & 0xFFFFu);
}

template <typename Regs> bool write_verify(Regs &r, uint32_t offset, uint32_t mask, uint32_t value) noexcept {
    r.wr32(offset, masked(mask, value));
    return (r.rd32(offset) & mask) == (value & mask);
}

/* Hold I2C6 in reset while switching its clock mux, ungate both clocks so synchronous reset propagates
 * (Fig. 2-2 p.31), and release reset into idle state. */
template <typename Cru> bool connect_i2c6_clocks(Cru &cru) noexcept {
    if (!write_verify(cru, kCruSoftrstCon10, kPresetnI2c6Bit, kPresetnI2c6Bit)) return false;
    if (!write_verify(cru, kCruSoftrstCon11, kResetnI2c6Bit, kResetnI2c6Bit)) return false;
    if (!write_verify(cru, kCruClkselCon38, kClkI2c6SelBit, 0u)) return false;
    if (!write_verify(cru, kCruGateCon10, kPclkI2c6GateBit, 0u)) return false;
    if (!write_verify(cru, kCruGateCon11, kClkI2c6GateBit, 0u)) return false;
    if (!write_verify(cru, kCruSoftrstCon10, kPresetnI2c6Bit, 0u)) return false;
    if (!write_verify(cru, kCruSoftrstCon11, kResetnI2c6Bit, 0u)) return false;
    return true;
}

/* Bring up I2C6 clocks and attach GPIO4_B0/B1 to I2C6_M3 (Orange Pi 5). */
template <typename Ioc, typename Cru> bool connect_i2c6(Ioc &ioc, Cru &cru) noexcept {
    if (!connect_i2c6_clocks(cru)) return false;
    if (!write_verify(ioc, kBusIocGpio4BL, kI2c6PinMask, kI2c6PinVal)) return false;
    return true;
}

/* Bring up I2C6 clocks and attach GPIO0_C7/D0 to I2C6_M0 (Radxa ROCK 5B; leaves GPIO4_B0 untouched). */
template <typename Pmu2Ioc, typename BusIoc, typename Cru>
bool connect_i2c6_m0(Pmu2Ioc &pmu2_ioc, BusIoc &bus_ioc, Cru &cru) noexcept {
    if (!connect_i2c6_clocks(cru)) return false;
    if (!write_verify(pmu2_ioc, kPmu2IocGpio0CH, kGpio0C7Mask, kPmu2ToBusC7)) return false;
    if (!write_verify(pmu2_ioc, kPmu2IocGpio0DL, kGpio0D0Mask, kPmu2ToBusD0)) return false;
    if (!write_verify(bus_ioc, kBusIocGpio0CH, kGpio0C7Mask, kI2c6M0SdaVal)) return false;
    if (!write_verify(bus_ioc, kBusIocGpio0DL, kGpio0D0Mask, kI2c6M0SclVal)) return false;
    return true;
}

template <typename Regs, void (*Delay)(uint32_t us)> class Master {
  public:
    Regs regs{};

    void init() noexcept {
        regs.wr32(kCon, 0u);
        regs.wr32(kIen, 0u);
        regs.wr32(kCon1, 0u);
        regs.wr32(kDbgCtrl, 0u);
        regs.wr32(kClkDiv, kClkDiv100k);
        regs.wr32(kIpd, kIpdAll);
    }

    template <unsigned N> bool read(uint8_t reg, uint8_t (&data)[N]) noexcept {
        static_assert(N >= 1u && N <= 7u, "read length must be 1..7 bytes");
        constexpr uint32_t con = kConEn | kConModeMix | kConAct2Nak | kConAckNak;
        if (!start_bus(con)) return false;

        regs.wr32(kMrxAddr, kAddrLowVld | (static_cast<uint32_t>(kSlaveAddr) << 1));
        regs.wr32(kMrxRAddr, kAddrLowVld | reg);
        regs.wr32(kMrxCnt, N);

        const uint32_t ipd = wait_ipd(kIpdMbrf | kIpdNak, kDataPolls);
        const bool ok = (ipd & kIpdMbrf) != 0u && (ipd & kIpdNak) == 0u;
        uint32_t words[2]{};
        if (ok) {
            words[0] = regs.rd32(kRxData0);
            if constexpr (N > 4u) words[1] = regs.rd32(kRxData0 + 4u);
        }
        if (!finish_stop(con) || !ok) return false;

        for (unsigned i = 0u; i < N; ++i)
            data[i] = static_cast<uint8_t>(words[i / 4u] >> ((i % 4u) * 8u));
        return true;
    }

    template <unsigned N> bool write(uint8_t reg, const uint8_t (&data)[N]) noexcept {
        static_assert(N >= 1u && N <= 7u, "write length must be 1..7 bytes");
        constexpr uint32_t con = kConEn | kConModeTx | kConAct2Nak;
        if (!start_bus(con)) return false;

        uint8_t buf[9]{};
        buf[0] = static_cast<uint8_t>(kSlaveAddr << 1);
        buf[1] = reg;
        for (unsigned i = 0u; i < N; ++i)
            buf[2u + i] = data[i];

        const unsigned total = N + 2u;
        for (unsigned w = 0u; w * 4u < total; ++w) {
            uint32_t word = 0u;
            for (unsigned b = 0u; b < 4u && w * 4u + b < total; ++b)
                word |= static_cast<uint32_t>(buf[w * 4u + b]) << (b * 8u);
            regs.wr32(kTxData0 + w * 4u, word);
        }
        regs.wr32(kMtxCnt, total);

        const uint32_t ipd = wait_ipd(kIpdMbtf | kIpdNak, kDataPolls);
        const bool ok = (ipd & kIpdMbtf) != 0u && (ipd & kIpdNak) == 0u;
        return finish_stop(con) && ok;
    }

  private:
    static constexpr uint32_t kPollUs = 10u;
    static constexpr uint32_t kCtrlPolls = 1000u; /* 10 ms limit for START/STOP */
    static constexpr uint32_t kDataPolls = 2000u; /* 20 ms limit for TX/RX (allows clock stretching) */

    uint32_t wait_ipd(uint32_t mask, uint32_t polls) noexcept {
        for (uint32_t i = 0u; i <= polls; ++i) {
            const uint32_t ipd = regs.rd32(kIpd);
            if ((ipd & mask) != 0u) return ipd;
            if (i < polls) Delay(kPollUs);
        }
        return 0u;
    }

    bool start_bus(uint32_t con) noexcept {
        regs.wr32(kCon, 0u);
        regs.wr32(kIpd, kIpdAll);
        regs.wr32(kCon, con);
        regs.wr32(kCon, con | kConStart);
        if ((wait_ipd(kIpdStart, kCtrlPolls) & kIpdStart) == 0u) {
            finish_stop(con);
            return false;
        }
        regs.wr32(kIpd, kIpdAll & ~kIpdNak);
        regs.wr32(kCon, con); /* clear start before launching data phase */
        return true;
    }

    /* Always attempt STOP to release the bus, then disable the controller so its drivers idle.
     * Preserve kIpdNak until after STOP finishes so a late NAK is never cleared unseen. */
    bool finish_stop(uint32_t con) noexcept {
        regs.wr32(kIpd, kIpdAll & ~kIpdNak);
        regs.wr32(kCon, con | kConStop);
        const uint32_t stop_ipd = wait_ipd(kIpdStop, kCtrlPolls);
        uint32_t end_ipd = stop_ipd | regs.rd32(kIpd);
        regs.wr32(kCon, 0u);
        end_ipd |= regs.rd32(kIpd);
        regs.wr32(kIpd, kIpdAll);
        return (stop_ipd & kIpdStop) != 0u && (end_ipd & kIpdNak) == 0u;
    }
};

} // namespace malum::i2c
