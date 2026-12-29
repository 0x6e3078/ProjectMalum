// SPDX-License-Identifier: MIT
#pragma once

#include "rk3588_power_proto.hpp"

namespace malum::rk3588_power {

// RK3588 TRM Part 1, pp.16,18. PMU/CRU bases and status offsets in rk3588_power_proto.hpp.
inline constexpr uint32_t kGpuPhys = 0xfb000000;
enum class GpuPower { Ready, Voltage, Pll, Clock, Gate, Domain, Repair, Reset, Bus };

// Single boot thread, before any GPU access. Never cycle a live domain or alter its rail.
// After a partial power-up leave clocks supplied: a pending repair must be allowed to finish.
template <class Region, class Delay> GpuPower start_gpu(Region &cru, Region &pmu, Delay delay_us) noexcept {
    constexpr uint32_t voltage = 0x8158; // VD_GPU off enable, p.1198
    if (pmu.rd32(voltage) & 1) return GpuPower::Voltage;

    // Require normal locked GPLL (pp.57-58,60-61). Even the largest PLL Fout
    // in the p.31 table (6600 MHz) divided by 12 is below the 594 MHz board limit.
    if ((cru.rd32(0x280) & 12) != 4 || (cru.rd32(0x1c4) & (1u << 13)) || !(cru.rd32(0x1d8) & (1u << 15)))
        return GpuPower::Pll;

    const auto configure = [](Region &r, uint32_t offset, uint32_t mask, uint32_t value) {
        r.wr32(offset, (mask << 16) | value);
        return (r.rd32(offset) & mask) == value;
    };
    // CLKSEL_CON158 p.107: source_t, GPLL, divide by div_con+1 in one write.
    // GATE_CON66 pp.161-162: GPU, core group, stacks, BIUs and roots only.
    if (!configure(cru, 0x578, 0x40ff, 11)) return GpuPower::Clock;
    if (!configure(cru, 0x908, 0x7fda, 0)) return GpuPower::Gate;

    const auto wait = [&](uint32_t offset, uint32_t mask, uint32_t expected) {
        // Local 100 ms budget per handshake, including power-up count (p.1208).
        for (unsigned i = 0; i < 10000; ++i) {
            if ((pmu.rd32(offset) & mask) == expected) return true;
            delay_us(10);
        }
        return false;
    };
    // TRM Part 1 pp.1240,1269: select hardware repair before requesting VD_GPU.
    if (!(pmu.rd32(0x8204) & 2) && !configure(pmu, 0x8204, 2, 2)) return GpuPower::Repair;
    // Software power request pp.1195-96, power status pp.1204-07, BISR pp.1264-66.
    if (!configure(pmu, 0x814c, 1, 0) || !wait(0x8180, 1, 0)) return GpuPower::Domain;
    if (!wait(kPmuRepairStatus, 2, 2)) return GpuPower::Repair;

    // SOFTRST_CON66 pp.197-198: release GPU, SYS and BIU resets.
    if (!configure(cru, 0xb08, 0x5f30, 0)) return GpuPower::Reset;
    // Clear software idle request, wait for both ACK and STS (pp.1179-80,1182-87).
    if (!configure(pmu, 0x810c, 1, 0) || !wait(0x8118, 1, 0) || !wait(kPmuIdleStatus, 1, 0))
        return GpuPower::Bus;
    return GpuPower::Ready;
}

} // namespace malum::rk3588_power
