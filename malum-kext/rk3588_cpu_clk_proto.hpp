// SPDX-License-Identifier: MIT
#pragma once
/* Pure Radxa ROCK 5B (RK3588) CPU/L3 SCMI clock & RK8602/RK8603 I2C0 voltage protocol helpers.
 * Shared by rk3588_cpu_clk.cpp and C++20 host unit tests.
 *
 * Verified against:
 *   - ROCK 5B U-Boot DTB (u-boot-inindev-v2025.10-rock5b.bin):
 *       /firmware/scmi (arm,smc-id = 0x82000010, protocol@14),
 *       /reserved-memory/shmem@10f000 (0x0010F000, size 0x100),
 *       /i2c@fd880000 (i2c0m2 -> GPIO0_D1/D2 func 3),
 *       /i2c@fd880000/regulator@42 (rockchip,rk8602 vdd_cpu_big0_s0, fcs,suspend-voltage-selector=1),
 *       /i2c@fd880000/regulator@43 (rockchip,rk8603 vdd_cpu_big1_s0, fcs,suspend-voltage-selector=1)
 *   - ARM DEN0056 (SCMI Shared Memory Transport + Clock Management Protocol 0x14)
 *   - Linux v6.14 drivers/clk/rockchip/clk-rk3588.c (PCLK_I2C0/CLK_I2C0) & arch/arm64/boot/dts/rockchip/rk3588-opp.dtsi
 *   - Project Malum (MordorMinion) v2026.10-rk3588-cpu-clock.patch (rkcpu.c reference for safety invariants)
 */

#include <stdint.h>

namespace malum::rk3588_cpu_clk {

/* Verified RK3588 physical addresses & SCMI parameters (ROCK 5B DTB). */
inline constexpr uint64_t kScmiSmcId = 0x82000010ULL;
inline constexpr uint64_t kScmiShmemPhys = 0x0010F000ULL;
inline constexpr uint32_t kScmiShmemSize = 0x100u;

inline constexpr uint64_t kPmuCruPhys = 0xFD7F0000ULL;
inline constexpr uint64_t kPmu2IocPhys = 0xFD5F4000ULL;
inline constexpr uint64_t kI2c0Phys = 0xFD880000ULL;

/* PMU_CRU registers for I2C0 (drivers/clk/rockchip/clk-rk3588.c):
 *   PMU_CLKSEL_CON(3) bit 6: 0 = clk_pmu1_200m_src (200 MHz), 1 = clk_pmu1_100m_src
 *   PMU_CLKGATE_CON(2) bit 1 = PCLK_I2C0, bit 2 = CLK_I2C0 (0 = ungate) */
inline constexpr uint32_t kPmuClkSel3Off = 0x030Cu;
inline constexpr uint16_t kPmuClkSel3I2c0Mask = 1u << 6;
inline constexpr uint32_t kPmuClkGate2Off = 0x0808u;
inline constexpr uint16_t kPmuClkGate2I2c0Mask = (1u << 1) | (1u << 2);

/* PMU2_IOC GPIO0D_IOMUX_SEL_L (+0x0C): GPIO0_D1 [7:4] & GPIO0_D2 [11:8] = func 3 (i2c0m2).
 * Leaves GPIO0_D0 [3:0] (I2C6 RTC) untouched via Rockchip HIWORD_UPDATE mask 0x0FF0. */
inline constexpr uint32_t kPmu2IocGpio0dSelL = 0x000Cu;
inline constexpr uint16_t kGpio0dI2c0M2Val = (3u << 4) | (3u << 8);
inline constexpr uint16_t kGpio0dI2c0M2Mask = 0x0FF0u;

constexpr uint32_t hiword_update(uint16_t val, uint16_t mask) noexcept {
    return (static_cast<uint32_t>(mask) << 16) | static_cast<uint32_t>(val & mask);
}

/* RK8602 (0x42, vdd_cpu_big0_s0) and RK8603 (0x43, vdd_cpu_big1_s0) on I2C0.
 * ROCK 5B DTB sets fcs,suspend-voltage-selector = 1 -> active selector is VSEL0_A (reg 0x06):
 *   V_out = 500,000 uV + 6,250 uV * vsel (0..160). */
inline constexpr uint8_t kRk8602Big0Addr = 0x42u;
inline constexpr uint8_t kRk8603Big1Addr = 0x43u;
inline constexpr uint8_t kRk8602Vsel0Reg = 0x06u;

inline constexpr uint32_t kRk8602BaseUv = 500000u;
inline constexpr uint32_t kRk8602StepUv = 6250u;
inline constexpr uint32_t kRk8602MinValidUv = 550000u;
inline constexpr uint32_t kRk8602MaxSafeUv = 1000000u; /* Linux rk3588-opp.dtsi max stock A76 OPP */
inline constexpr uint32_t kRk8602MaxChipUv = 1050000u; /* ROCK 5B DTB regulator-max-microvolt */
inline constexpr uint8_t kRk8602MinValidVsel = 8u;     /* 550,000 uV */
inline constexpr uint8_t kRk8602MaxSafeVsel = 80u;     /* 1,000,000 uV */
inline constexpr uint8_t kRk8602MaxChipVsel = 88u;     /* 1,050,000 uV */

constexpr uint32_t rk8602_vsel_to_uv(uint8_t vsel) noexcept {
    return kRk8602BaseUv + static_cast<uint32_t>(vsel) * kRk8602StepUv;
}

constexpr bool rk8602_vsel_valid(uint8_t vsel) noexcept {
    return vsel >= kRk8602MinValidVsel && vsel <= kRk8602MaxChipVsel;
}

/* Convert target microvolts to RK8602/RK8603 VSEL (ceiling step so cores are never undervolted). */
constexpr bool rk8602_uv_to_vsel(uint32_t uv, uint8_t &out_vsel) noexcept {
    if (uv < kRk8602MinValidUv || uv > kRk8602MaxSafeUv) return false;
    const uint32_t step = (uv - kRk8602BaseUv + kRk8602StepUv - 1u) / kRk8602StepUv;
    if (step < kRk8602MinValidVsel || step > kRk8602MaxSafeVsel) return false;
    out_vsel = static_cast<uint8_t>(step);
    return true;
}

/* Up-only voltage step on an RK8602/RK8603 rail: never lowers voltage under running cores,
 * validates initial register plausibility, waits 2 ms for slew, and verifies readback. */
template <typename Bus>
inline bool raise_rk8602_rail(Bus &bus, uint8_t addr, uint32_t target_uv, void (*delay_us)(uint32_t),
                              uint32_t &out_final_uv) noexcept {
    uint8_t want = 0u;
    if (!rk8602_uv_to_vsel(target_uv, want)) return false;

    uint8_t have = 0u;
    if (!bus.read(addr, kRk8602Vsel0Reg, have) || !rk8602_vsel_valid(have)) return false;
    if (have >= want) {
        out_final_uv = rk8602_vsel_to_uv(have);
        return true;
    }

    if (!bus.write(addr, kRk8602Vsel0Reg, want)) return false;
    delay_us(2000u);

    uint8_t readback = 0u;
    if (!bus.read(addr, kRk8602Vsel0Reg, readback) || readback != want) return false;
    out_final_uv = rk8602_vsel_to_uv(readback);
    return true;
}

/* Verified Linux rk3588-opp.dtsi operating points. */
struct CpuOpp {
    uint32_t mhz;
    uint32_t microvolts;
};

inline constexpr uint32_t kDefaultA76Mhz = 2400u;
inline constexpr uint32_t kDefaultA55Mhz = 1200u;

constexpr bool lookup_a76_opp(uint32_t mhz, CpuOpp &out) noexcept {
    switch (mhz) {
    case 816u: out = {816u, 675000u}; return true;
    case 1008u: out = {1008u, 675000u}; return true;
    case 1200u: out = {1200u, 675000u}; return true;
    case 1416u: out = {1416u, 725000u}; return true;
    case 1608u: out = {1608u, 762500u}; return true;
    case 1800u: out = {1800u, 850000u}; return true;
    case 2016u: out = {2016u, 925000u}; return true;
    case 2208u: out = {2208u, 987500u}; return true;
    case 2400u: out = {2400u, 1000000u}; return true;
    default: return false;
    }
}

/* A55 + L3 share vdd_cpu_lit_s0 (RK806 DCDC2, 750 mV OTP boot rail). Without RK806 SPI2
 * voltage control, cap at 1200 MHz (712.5 mV OPP) so the rail is never exceeded. */
constexpr bool lookup_a55_opp(uint32_t mhz, CpuOpp &out) noexcept {
    switch (mhz) {
    case 594u: out = {594u, 675000u}; return true;
    case 816u: out = {816u, 675000u}; return true;
    case 1008u: out = {1008u, 675000u}; return true;
    case 1200u: out = {1200u, 712500u}; return true;
    default: return false;
    }
}

/* ARM SCMI Shared Memory Transport (SMT) offsets (ARM DEN0056 / U-Boot smt.h). */
inline constexpr uint32_t kShmemChanStatus = 0x04u;
inline constexpr uint32_t kShmemFlags = 0x10u;
inline constexpr uint32_t kShmemLength = 0x14u;
inline constexpr uint32_t kShmemMsgHeader = 0x18u;
inline constexpr uint32_t kShmemPayload = 0x1Cu;

inline constexpr uint32_t kShmemChanFree = 1u << 0;
inline constexpr uint32_t kShmemChanError = 1u << 1;

inline constexpr uint8_t kScmiProtoClock = 0x14u;
inline constexpr uint8_t kScmiClkRateSet = 0x05u;
inline constexpr uint8_t kScmiClkRateGet = 0x06u;

inline constexpr uint32_t kScmiClkA55 = 0u;
inline constexpr uint32_t kScmiClkL3 = 1u;
inline constexpr uint32_t kScmiClkBig0 = 2u;
inline constexpr uint32_t kScmiClkBig1 = 3u;

constexpr uint32_t scmi_make_header(uint8_t proto_id, uint8_t msg_id, uint16_t token) noexcept {
    return static_cast<uint32_t>(msg_id) | (static_cast<uint32_t>(proto_id) << 10) |
           ((static_cast<uint32_t>(token) & 0x3FFu) << 18);
}

template <typename ShmemRegs, uint64_t (*DoorbellFn)(uint64_t)> class ScmiClockClient {
  public:
    explicit ScmiClockClient(ShmemRegs &shmem) noexcept : shmem_(shmem) {}

    bool get_rate(uint32_t clk_id, uint64_t &out_hz) noexcept {
        if ((shmem_.rd32(kShmemChanStatus) & kShmemChanFree) == 0u) return false;
        shmem_.wr32(kShmemChanStatus, 0u);
        shmem_.wr32(kShmemFlags, 0u); /* synchronous polling */
        shmem_.wr32(kShmemLength, 8u);
        shmem_.wr32(kShmemMsgHeader, scmi_make_header(kScmiProtoClock, kScmiClkRateGet, next_token_++));
        shmem_.wr32(kShmemPayload, clk_id);

        if (DoorbellFn(kScmiSmcId) != 0ULL) return false;
        const uint32_t st = shmem_.rd32(kShmemChanStatus);
        if ((st & kShmemChanFree) == 0u || (st & kShmemChanError) != 0u) return false;
        if (shmem_.rd32(kShmemLength) < 16u) return false;
        if (static_cast<int32_t>(shmem_.rd32(kShmemPayload)) != 0) return false;

        const uint64_t lo = shmem_.rd32(kShmemPayload + 4u);
        const uint64_t hi = shmem_.rd32(kShmemPayload + 8u);
        out_hz = (hi << 32) | lo;
        return true;
    }

    bool set_rate(uint32_t clk_id, uint64_t hz) noexcept {
        if (hz == 0ULL) return false;
        if ((shmem_.rd32(kShmemChanStatus) & kShmemChanFree) == 0u) return false;
        shmem_.wr32(kShmemChanStatus, 0u);
        shmem_.wr32(kShmemFlags, 0u); /* synchronous polling */
        shmem_.wr32(kShmemLength, 20u);
        shmem_.wr32(kShmemMsgHeader, scmi_make_header(kScmiProtoClock, kScmiClkRateSet, next_token_++));
        shmem_.wr32(kShmemPayload + 0u, 0u); /* flags: synchronous, round-down/closest */
        shmem_.wr32(kShmemPayload + 4u, clk_id);
        shmem_.wr32(kShmemPayload + 8u, static_cast<uint32_t>(hz & 0xFFFFFFFFULL));
        shmem_.wr32(kShmemPayload + 12u, static_cast<uint32_t>(hz >> 32));

        if (DoorbellFn(kScmiSmcId) != 0ULL) return false;
        const uint32_t st = shmem_.rd32(kShmemChanStatus);
        if ((st & kShmemChanFree) == 0u || (st & kShmemChanError) != 0u) return false;
        if (shmem_.rd32(kShmemLength) < 8u) return false;
        return static_cast<int32_t>(shmem_.rd32(kShmemPayload)) == 0;
    }

  private:
    ShmemRegs &shmem_;
    uint16_t next_token_ = 1u;
};

} // namespace malum::rk3588_cpu_clk
