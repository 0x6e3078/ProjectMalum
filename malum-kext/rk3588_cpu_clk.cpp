// SPDX-License-Identifier: MIT
/* Radxa ROCK 5B (RK3588) CPU & L3 Clock / Voltage Bring-Up.
 *
 * U-Boot leaves RK3588 Cortex-A76 clusters at 816 MHz and Cortex-A55 + L3 at 594 MHz.
 * Requires rk3588_thermal::thermal_guard_ready() (7-channel TSADC valid + hardware CRU
 * thermal shutdown armed + PWM1 fan running) before raising any supply voltage or clock.
 *
 * Boot-args:
 *   malum_a76_mhz=<0|816..2400>  (default 2400; 0 leaves A76 clocks/rails untouched)
 *   malum_a55_mhz=<0|594..1200>  (default 1200; 0 leaves A55+L3 untouched)
 */

#include "rk3588_cpu_clk_proto.hpp"
#include "rk3588_i2c.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_thermal {
bool thermal_guard_ready() noexcept;
}

namespace malum::rk3588_cpu_clk {
namespace {

uint64_t scmi_smc_doorbell(uint64_t fid) noexcept {
#if defined(__aarch64__)
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = 0ULL;
    register uint64_t x2 __asm__("x2") = 0ULL;
    register uint64_t x3 __asm__("x3") = 0ULL;
    __asm__ volatile("dsb sy\n"
                     "smc #0\n"
                     "dsb sy\n"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "memory");
    return x0;
#else
    (void)fid;
    return ~0ULL;
#endif
}

using I2c0Bus = rk3588_i2c::Master<MmioRegion, kpi_IODelay>;

bool init_i2c0_bus(I2c0Bus &bus) noexcept {
    MmioRegion pmu_cru{}, pmu2_ioc{};
    if (!pmu_cru.map(kPmuCruPhys, 0x1000u) || !pmu2_ioc.map(kPmu2IocPhys, 0x1000u) ||
        !bus.regs.map(kI2c0Phys, 0x1000u)) {
        return false;
    }
    /* Select 200 MHz parent on CLK_I2C0, ungate PCLK_I2C0 + CLK_I2C0, mux GPIO0_D1/D2 to i2c0m2. */
    pmu_cru.wr32(kPmuClkSel3Off, hiword_update(0u, kPmuClkSel3I2c0Mask));
    pmu_cru.wr32(kPmuClkGate2Off, hiword_update(0u, kPmuClkGate2I2c0Mask));
    pmu2_ioc.wr32(kPmu2IocGpio0dSelL, hiword_update(kGpio0dI2c0M2Val, kGpio0dI2c0M2Mask));
    kpi_IODelay(20u);
    bus.set_speed(100u);
    return true;
}

uint32_t hz_to_mhz(uint64_t hz) noexcept {
    return static_cast<uint32_t>(hz / 1000000ULL);
}

} // namespace

bool configure_clocks() noexcept {
    if (!rk3588_thermal::thermal_guard_ready()) {
        klog("[RK3588-CLK] thermal guard not ready -> keeping U-Boot clocks\n");
        return false;
    }

    uint32_t req_a76_mhz = kDefaultA76Mhz;
    uint32_t req_a55_mhz = kDefaultA55Mhz;
    (void)kpi_PE_parse_boot_argn("malum_a76_mhz", &req_a76_mhz, sizeof(req_a76_mhz));
    (void)kpi_PE_parse_boot_argn("malum_a55_mhz", &req_a55_mhz, sizeof(req_a55_mhz));

    MmioRegion shmem{};
    if (!shmem.map(kScmiShmemPhys, kScmiShmemSize)) {
        klog("[RK3588-CLK] failed to map SCMI shmem @ 0x%llx\n",
             static_cast<unsigned long long>(kScmiShmemPhys));
        return false;
    }

    ScmiClockClient<MmioRegion, scmi_smc_doorbell> scmi{shmem};
    uint64_t init_rates[4]{};
    bool scmi_ok = true;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (!scmi.get_rate(i, init_rates[i])) scmi_ok = false;
    }
    if (!scmi_ok) {
        klog("[RK3588-CLK] SCMI CLOCK_RATE_GET failed -> keeping U-Boot clocks\n");
        return false;
    }
    klog("[RK3588-CLK] initial: A55=%uMHz L3=%uMHz A76_0=%uMHz A76_1=%uMHz\n", hz_to_mhz(init_rates[0]),
         hz_to_mhz(init_rates[1]), hz_to_mhz(init_rates[2]), hz_to_mhz(init_rates[3]));

    /* 1. Raise Cortex-A55 + L3 (within 750 mV RK806 BUCK2 boot rail, capped at 1200 MHz / 712.5 mV). */
    if (req_a55_mhz != 0u) {
        CpuOpp a55_opp{};
        if (!lookup_a55_opp(req_a55_mhz, a55_opp)) {
            klog("[RK3588-CLK] unsupported malum_a55_mhz=%u (supported: 0,594,816,1008,1200)\n", req_a55_mhz);
        } else if (scmi.set_rate(kScmiClkA55, static_cast<uint64_t>(a55_opp.mhz) * 1000000ULL)) {
            kpi_IODelay(2000u);
        } else {
            klog("[RK3588-CLK] SCMI set A55=%uMHz failed\n", a55_opp.mhz);
        }
    }

    /* 2. Raise RK8602 (0x42) & RK8603 (0x43) rails on I2C0, verify readback, then raise A76 clusters. */
    uint32_t big0_uv = 0u;
    uint32_t big1_uv = 0u;
    if (req_a76_mhz != 0u) {
        CpuOpp a76_opp{};
        if (!lookup_a76_opp(req_a76_mhz, a76_opp)) {
            klog("[RK3588-CLK] unsupported malum_a76_mhz=%u (supported: 0,816..2400 OPP)\n", req_a76_mhz);
        } else {
            I2c0Bus i2c0{};
            if (!init_i2c0_bus(i2c0)) {
                klog("[RK3588-CLK] failed to map I2C0 MMIO -> A76 clocks unchanged\n");
            } else if (!raise_rk8602_rail(i2c0, kRk8602Big0Addr, a76_opp.microvolts, kpi_IODelay, big0_uv) ||
                       !raise_rk8602_rail(i2c0, kRk8603Big1Addr, a76_opp.microvolts, kpi_IODelay, big1_uv)) {
                klog("[RK3588-CLK] RK8602/RK8603 raise to %u uV failed -> A76 clocks unchanged\n",
                     a76_opp.microvolts);
            } else {
                const uint64_t target_hz = static_cast<uint64_t>(a76_opp.mhz) * 1000000ULL;
                const bool ok0 = scmi.set_rate(kScmiClkBig0, target_hz);
                const bool ok1 = scmi.set_rate(kScmiClkBig1, target_hz);
                kpi_IODelay(2000u);
                if (!ok0 || !ok1) {
                    klog("[RK3588-CLK] SCMI set A76=%uMHz partial/failed (ok0=%u ok1=%u)\n", a76_opp.mhz,
                         ok0 ? 1u : 0u, ok1 ? 1u : 0u);
                }
            }
        }
    }

    uint64_t final_rates[4]{};
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (!scmi.get_rate(i, final_rates[i])) final_rates[i] = init_rates[i];
    }
    klog("[RK3588-CLK] ONLINE! A55=%uMHz L3=%uMHz A76_0=%uMHz A76_1=%uMHz vdd_big=%u/%umV\n",
         hz_to_mhz(final_rates[0]), hz_to_mhz(final_rates[1]), hz_to_mhz(final_rates[2]),
         hz_to_mhz(final_rates[3]), big0_uv / 1000u, big1_uv / 1000u);
    return true;
}

} // namespace malum::rk3588_cpu_clk
