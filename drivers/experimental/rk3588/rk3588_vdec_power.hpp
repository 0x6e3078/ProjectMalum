// SPDX-License-Identifier: MIT
/* Power, clocks and reset of RKVDEC0, the first core of the RK3588's video decoder.
 *
 * Written from TASK.md and from the manual only: Rockchip RK3588 TRM Part 1, V1.0, 9 March 2022.
 * "p. 1195" is a page of it, as printed at its foot. "[M]" is a measurement, "[S]" a wish, both from TASK.md. */
#pragma once
#include <stdint.h>

namespace malum::vdec_power {

/* ---- Registers of the PMU, which begins at 0xFD8D0000 (p. 18) ---- */
namespace pmu_reg {
inline constexpr uint32_t idle_request =
    0x810C; /* p. 1179, PMU_BIU_IDLE_SFTCON0: 1 asks the bus unit to rest */
inline constexpr uint32_t idle_answer = 0x8118;  /* p. 1182, PMU_BIU_IDLE_ACK_STS0: 1, acknowledged */
inline constexpr uint32_t idle_state = 0x8120;   /* p. 1185, PMU_BIU_IDLE_STS0: 1, idle */
inline constexpr uint32_t power_switch = 0x814C; /* p. 1195, PMU_PWR_GATE_SFTCON0: 1 switches off */
inline constexpr uint32_t power_state = 0x8180;  /* p. 1204, PMU_PWR_GATE_STS0: 1, power is down */
inline constexpr uint32_t repair_on = 0x8204;    /* p. 1238, PMU_BISR_CON1: 1, hardware repairs the memory */
inline constexpr uint32_t repair_state =
    0x8290; /* p. 1264, PMU_BISR_STS4: 1, power is up and repair complete */
} // namespace pmu_reg

/* ---- Registers of the CRU, which begins at 0xFD7C0000 (pp. 18, 29) ---- */
namespace cru_reg {
inline constexpr uint32_t bus_speed = 0x0464;  /* p. 86, CRU_CLKSEL_CON89 */
inline constexpr uint32_t bits_speed = 0x0468; /* p. 87, CRU_CLKSEL_CON90 */
inline constexpr uint32_t core_speed = 0x046C; /* p. 87, CRU_CLKSEL_CON91 */
inline constexpr uint32_t vdpu_speed = 0x0488; /* p. 89, CRU_CLKSEL_CON98 */
inline constexpr uint32_t gates = 0x08A0;      /* p. 143, CRU_GATE_CON40: 1 stops a clock */
inline constexpr uint32_t vdpu_gates = 0x08B0; /* p. 145, CRU_GATE_CON44: 1 stops a clock */
inline constexpr uint32_t resets = 0x0AA0;     /* p. 186, CRU_SOFTRST_CON40: 1 holds in reset */
} // namespace cru_reg

inline constexpr uint32_t patience_us = 10000; /* [S] for each thing that is waited for */
/* How long a reset is held, and how long the parts get after it. The manual has no number (QUESTIONS.md, 9).
 * 10 us are 2000 periods of the slowest of these clocks, 200 MHz. */
inline constexpr uint32_t settle_us = 10;

/* Gives the bits of `mask` the values in `value`, unless they have them already. The upper half of each of these
 * registers says which of the lower bits a write changes (at every one of them: "write_enable", bits 31:16). */
template <class Registers>
void change(Registers &regs, uint32_t offset, uint32_t mask, uint32_t value) noexcept {
    if ((regs.rd32(offset) & mask) != value) regs.wr32(offset, mask << 16 | value);
}

/* ---- Domains ---- */

/* RKVDEC0 is in PD_RKVDEC0 of VD_VCODEC, with the bus unit BIU_RKVDEC0 (table 7-1, p. 1093). PD_VDPU has to be on,
 * with the clock of its bus unit running, for anything in PD_RKVDEC0 to work (table 7-3 and the text above it,
 * p. 1269). PD_VDPU is not inside of another domain (table 7-2, pp. 1268-1269, and figure 7-2, p. 1092). */
struct Domain {
    uint32_t power;  /* its bit in the power switch and in the power state */
    uint32_t repair; /* its bit in PMU_BISR_CON1 and in PMU_BISR_STS4 */
    uint32_t bus;    /* the bit of its bus unit in the request, the answer and the state */
    const char *no_power, *no_repair, *no_bus;
};
inline constexpr Domain vdpu{1u << 10, /* pp. 1195 and 1206, pd_vdpu */
                             1u << 9,  /* pp. 1239 and 1266, pd_vdpu */
                             1u << 8,  /* pp. 1180, 1184 and 1187, vdpu */
                             "PD_VDPU: the power did not come on",
                             "PD_VDPU: the memory repair did not end",
                             "PD_VDPU: the bus unit did not leave its idle state"};
inline constexpr Domain rkvdec0{1u << 8, /* pp. 1195 and 1206, pd_rkvdec0 */
                                1u << 7, /* pp. 1239 and 1266, pd_rkvdec0 */
                                1u << 6, /* pp. 1180, 1184 and 1187, rkvdec0 */
                                "PD_RKVDEC0: the power did not come on",
                                "PD_RKVDEC0: the memory repair did not end",
                                "PD_RKVDEC0: the bus unit did not leave its idle state"};
/* VD_VCODEC has a switch and a state, but no bus unit and no bit for repair (pp. 1196 and 1207, bit 2). */
inline constexpr uint32_t vcodec_power = 1u << 2;

template <class Registers, class Env>
bool until(Registers &regs, Env &env, uint32_t offset, uint32_t bits, uint32_t value) noexcept {
    return env.wait(patience_us, [&] { return (regs.rd32(offset) & bits) == value; });
}

/* Its switch is on, and so is its power. */
template <class Registers> bool has_power(Registers &pmu, uint32_t bit) noexcept {
    return ((pmu.rd32(pmu_reg::power_switch) | pmu.rd32(pmu_reg::power_state)) & bit) ==
           0; /* pp. 1195, 1204 */
}

/* p. 1269, "Software power up with hardware repair flow", steps 1 to 3. */
template <class Registers, class Env>
const char *power_up(Registers &pmu, const Domain &d, Env &env) noexcept {
    change(pmu, pmu_reg::repair_on, d.repair, d.repair); /* step 1; bits: p. 1239 */
    change(pmu, pmu_reg::power_switch, d.power, 0);      /* step 2; bits: p. 1195 */
    /* Step 3 asks for the state of the repair, which includes the power (p. 1266). The power's own state is asked
     * for first, so that a repair state from before the power went cannot be taken for the new one. */
    if (!until(pmu, env, pmu_reg::power_state, d.power, 0)) return d.no_power;           /* p. 1206 */
    if (!until(pmu, env, pmu_reg::repair_state, d.repair, d.repair)) return d.no_repair; /* p. 1266 */
    return nullptr;
}

/* A domain that has power already may still wait for its repair, if the call before this one gave up there. One that
 * was switched on without repair (p. 1269, the flow of that name) does not have its bit set (QUESTIONS.md, 11). */
template <class Registers, class Env>
const char *repair_end(Registers &pmu, const Domain &d, Env &env) noexcept {
    if (!(pmu.rd32(pmu_reg::repair_on) & d.repair)) return nullptr;                            /* p. 1239 */
    return until(pmu, env, pmu_reg::repair_state, d.repair, d.repair) ? nullptr : d.no_repair; /* p. 1266 */
}

/* pp. 1269-1270, the same flow, steps 4 and 5. */
template <class Registers, class Env>
const char *bus_resume(Registers &pmu, const Domain &d, Env &env) noexcept {
    change(pmu, pmu_reg::idle_request, d.bus, 0);                          /* step 4; bits: p. 1180 */
    if (!until(pmu, env, pmu_reg::idle_answer, d.bus, 0)) return d.no_bus; /* step 5; bits: p. 1184 */
    if (!until(pmu, env, pmu_reg::idle_state, d.bus, 0)) return d.no_bus;  /* step 5; bits: p. 1187 */
    return nullptr;
}

/* ---- Clocks ---- */

/* A divider's field holds the divisor less one: "by (div_con + 1)", pp. 86-89. GPLL has 1188 MHz, CPLL 1500 [M]. */
inline constexpr uint32_t half = 2 - 1;

/* All sources and dividers first, then the gates. The CRU is not in a domain that is switched here (table 7-1,
 * p. 1097: CRU_NS is in ALIVE), so this may come before the power. It has to come before a bus unit is asked for
 * anything: p. 1269 wants its clock active, and out of reset aclk_rkvdec0_root hangs on AUPLL (p. 87), of which
 * nothing is known. */
template <class Registers> void clocks_on(Registers &cru) noexcept {
    change(cru, cru_reg::vdpu_speed, /* p. 89. Bits 8:7, aclk_vdpu_low_root, stay as they are */
           3u << 9 | 3u << 5 | 0x1Fu,
           0u << 9 |                /* hclk_vdpu_root_sel, 10:9: clk_matrix_200m_src */
               1u << 5 | half);     /* aclk_vdpu_root_sel, 6:5: CPLL; _div, 4:0: 750 MHz */
    change(cru, cru_reg::bus_speed, /* pp. 86-87 */
           3u << 14 | 0x1Fu << 9 | 3u << 7 | 0x1Fu << 2 | 3u,
           1u << 14 |
               half << 9 | /* aclk_rkvdec_ccu_sel, 15:14: CPLL; _div, 13:9: 750 MHz (QUESTIONS.md, 7) */
               1u << 7 | half << 2 | /* aclk_rkvdec0_root_sel, 8:7: CPLL; _div, 6:2: 750 MHz */
               0u);                  /* hclk_rkvdec0_root_sel, 1:0: clk_matrix_200m_src */
    change(cru, cru_reg::bits_speed, /* p. 87 */
           3u << 11 | 0x1Fu << 6 | 1u << 5 | 0x1Fu,
           0u << 11 | half << 6 |            /* clk_rkvdec0_hevc_ca_sel, 12:11: GPLL; _div, 10:6: 594 MHz */
               0u << 5 | half);              /* clk_rkvdec0_ca_sel, 5: GPLL; _div, 4:0: 594 MHz */
    change(cru, cru_reg::core_speed,         /* p. 87 */
           1u << 5 | 0x1Fu, 0u << 5 | half); /* clk_rkvdec0_core_sel, 5: GPLL; _div, 4:0: 594 MHz */

    change(cru,
           cru_reg::vdpu_gates, /* p. 146: the roots and the bus unit of PD_VDPU, no other device in there */
           1u << 0 |            /* aclk_vdpu_root_en */
               1u << 1 |        /* aclk_vdpu_low_root_en */
               1u << 2 |        /* hclk_vdpu_root_en */
               1u << 4 |        /* aclk_vdpu_biu_en */
               1u << 5 |        /* aclk_vdpu_low_biu_en */
               1u << 6,         /* hclk_vdpu_biu_en */
           0);
    change(cru, cru_reg::gates, /* p. 143 */
           1u << 0 |            /* hclk_rkvdec0_root_en */
               1u << 1 |        /* aclk_rkvdec0_root_en */
               1u << 2 |        /* aclk_rkvdec_ccu_en */
               1u << 3 |        /* hclk_rkvdec0_en */
               1u << 4 |        /* aclk_rkvdec0_en */
               1u << 5 |        /* hclk_rkvdec0_biu_en */
               1u << 6 |        /* aclk_rkvdec0_biu_en */
               1u << 7 |        /* clk_rkvdec0_ca_en */
               1u << 8 |        /* clk_rkvdec0_hevc_ca_en */
               1u << 9,         /* clk_rkvdec0_core_en */
           0);
}

/* ---- Resets ---- */

/* Everything in PD_RKVDEC0: pp. 186-187. */
inline constexpr uint32_t all_resets = 1u << 2 | /* aresetn_rkvdec_ccu */
                                       1u << 3 | /* hresetn_rkvdec0 */
                                       1u << 4 | /* aresetn_rkvdec0 */
                                       1u << 5 | /* hresetn_rkvdec0_biu */
                                       1u << 6 | /* aresetn_rkvdec0_biu */
                                       1u << 7 | /* resetn_rkvdec0_ca */
                                       1u << 8 | /* resetn_rkvdec0_hevc_ca */
                                       1u << 9;  /* resetn_rkvdec0_core */

/* ---- What the driver calls ---- */

/* RKVDEC0 can be used from now on. Null, or a short text that says what did not happen. May be called when all or
 * some of it is on already: what is on is neither switched off nor reset. Not after a restart() that failed: then
 * only restart() again, as this one lets the core back onto the bus. */
template <class Registers, class Env> const char *on(Registers &pmu, Registers &cru, Env &env) noexcept {
    clocks_on(cru);

    if (!has_power(pmu, vcodec_power)) { /* p. 1269, "Software power up without repair flow", steps 1 and 2 */
        change(pmu, pmu_reg::power_switch, vcodec_power, 0);         /* p. 1196 */
        if (!until(pmu, env, pmu_reg::power_state, vcodec_power, 0)) /* p. 1207 */
            return "VD_VCODEC: the power did not come on";
    }

    /* before PD_RKVDEC0: table 7-3, p. 1269 */
    if (const char *what = has_power(pmu, vdpu.power) ? repair_end(pmu, vdpu, env) : power_up(pmu, vdpu, env))
        return what;
    if (const char *what = bus_resume(pmu, vdpu, env)) return what;

    if (!has_power(pmu, rkvdec0.power)) {
        /* Figure 2-2 and the list below it, p. 31, name everything that resets a part of the chip. Power that
         * comes back to a domain is not among them, so software has to do it: from before the power comes until
         * the clocks have run for a while with the power on (QUESTIONS.md, 8). */
        change(cru, cru_reg::resets, all_resets, all_resets); /* pp. 186-187 */
        if (const char *what = power_up(pmu, rkvdec0, env)) return what;
    } else if (const char *what = repair_end(pmu, rkvdec0, env)) {
        return what;
    }
    env.delay(settle_us);
    change(cru, cru_reg::resets, all_resets, 0); /* pp. 186-187; before the bus unit has to answer */
    env.delay(settle_us);
    return bus_resume(pmu, rkvdec0, env);
}

/* After a job that did not end, or ended with an error: afterwards nothing of the old job may write to memory any
 * more, the core has lost all its state, and the next job works. The domains around it stay on, as others use
 * them. Null, or what did not happen. The memory unit has forgotten everything too: iommu::start() comes next.
 *
 * If it fails, the old job may still have memory in its hands. A request to the bus unit that was not answered
 * stays, and restart() may be called again. */
template <class Registers, class Env> const char *restart(Registers &pmu, Registers &cru, Env &env) noexcept {
    /* All of it in reset, with power: the call before this one has switched the power off and on, and then gave up.
     * No job has run since, and a bus unit in reset cannot answer. on() goes on from there. */
    if (has_power(pmu, rkvdec0.power) &&
        (cru.rd32(cru_reg::resets) & all_resets) == all_resets) /* pp. 186-187 */
        return on(pmu, cru, env);
    if (has_power(pmu, rkvdec0.power)) {
        /* p. 1269, "Software power down flow". Nothing is put into reset before the power is gone: the manual has
         * no such step, and the bus unit must stay idle until then. */
        change(pmu, pmu_reg::idle_request, rkvdec0.bus, rkvdec0.bus);           /* step 1; p. 1180 */
        if (!until(pmu, env, pmu_reg::idle_answer, rkvdec0.bus, rkvdec0.bus) || /* step 2; p. 1184 */
            !until(pmu, env, pmu_reg::idle_state, rkvdec0.bus, rkvdec0.bus))    /* step 2; p. 1187 */
            return "PD_RKVDEC0: the bus unit did not become idle";
        change(pmu, pmu_reg::power_switch, rkvdec0.power, rkvdec0.power); /* step 3; p. 1195 */
    }
    if (!until(pmu, env, pmu_reg::power_state, rkvdec0.power, rkvdec0.power)) /* step 4; p. 1206 */
        return "PD_RKVDEC0: the power did not go off";
    return on(pmu, cru, env);
}

} // namespace malum::vdec_power
