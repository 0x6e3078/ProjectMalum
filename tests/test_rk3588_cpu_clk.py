"""Host unit tests for RK3588 CPU/L3 SCMI clock & RK8602/RK8603 I2C0 voltage protocol helpers."""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    return env


class TestRk3588CpuClk(unittest.TestCase):
    def test_scmi_rk8602_and_opp_tables_debug_and_release(self) -> None:
        cpp_src = r"""
#include <cstdint>
#include "rk3588_cpu_clk_proto.hpp"

using namespace malum::rk3588_cpu_clk;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)

struct FakeI2cBus {
    uint8_t vsel = 40u; /* 750,000 uV */
    uint32_t writes = 0u;
    bool silent = false;
    bool corrupt_readback = false;

    bool read(uint8_t dev, uint8_t reg, uint8_t &val) noexcept {
        if (silent || (dev != kRk8602Big0Addr && dev != kRk8603Big1Addr) || reg != kRk8602Vsel0Reg) {
            return false;
        }
        val = vsel;
        return true;
    }

    bool write(uint8_t dev, uint8_t reg, uint8_t val) noexcept {
        if (silent || (dev != kRk8602Big0Addr && dev != kRk8603Big1Addr) || reg != kRk8602Vsel0Reg) {
            return false;
        }
        ++writes;
        vsel = corrupt_readback ? static_cast<uint8_t>(val - 1u) : val;
        return true;
    }
};

static uint32_t g_delay_total_us = 0u;
static void fake_delay_us(uint32_t us) noexcept { g_delay_total_us += us; }

struct FakeShmem {
    uint32_t words[64]{};
    uint32_t rd32(uint32_t off) const noexcept { return words[off / 4u]; }
    void wr32(uint32_t off, uint32_t v) noexcept { words[off / 4u] = v; }
};

static FakeShmem *g_shmem = nullptr;
static uint64_t g_rates[4] = {594000000ULL, 594000000ULL, 816000000ULL, 816000000ULL};
static uint64_t g_last_fid = 0ULL;
static uint64_t g_smc_ret = 0ULL;
static int32_t g_scmi_status = 0;
static bool g_inject_chan_error = false;
static bool g_inject_short_len = false;

static uint64_t fake_doorbell(uint64_t fid) noexcept {
    g_last_fid = fid;
    if (g_smc_ret != 0ULL) return g_smc_ret;
    auto &m = *g_shmem;
    const uint32_t hdr = m.rd32(kShmemMsgHeader);
    const uint8_t msg_id = static_cast<uint8_t>(hdr & 0xFFu);
    const uint8_t proto = static_cast<uint8_t>((hdr >> 10) & 0xFFu);
    if (proto != kScmiProtoClock) {
        m.wr32(kShmemLength, 8u);
        m.wr32(kShmemPayload, static_cast<uint32_t>(-2));
        m.wr32(kShmemChanStatus, kShmemChanFree);
        return 0ULL;
    }
    if (msg_id == kScmiClkRateGet) {
        const uint32_t id = m.rd32(kShmemPayload);
        if (id >= 4u || g_scmi_status != 0) {
            m.wr32(kShmemLength, 8u);
            m.wr32(kShmemPayload, static_cast<uint32_t>(g_scmi_status != 0 ? g_scmi_status : -3));
        } else {
            m.wr32(kShmemLength, g_inject_short_len ? 12u : 16u);
            m.wr32(kShmemPayload + 0u, 0u);
            m.wr32(kShmemPayload + 4u, static_cast<uint32_t>(g_rates[id] & 0xFFFFFFFFULL));
            m.wr32(kShmemPayload + 8u, static_cast<uint32_t>(g_rates[id] >> 32));
        }
    } else if (msg_id == kScmiClkRateSet) {
        const uint32_t id = m.rd32(kShmemPayload + 4u);
        const uint64_t lo = m.rd32(kShmemPayload + 8u);
        const uint64_t hi = m.rd32(kShmemPayload + 12u);
        if (id >= 4u || g_scmi_status != 0) {
            m.wr32(kShmemLength, 8u);
            m.wr32(kShmemPayload, static_cast<uint32_t>(g_scmi_status != 0 ? g_scmi_status : -3));
        } else {
            g_rates[id] = (hi << 32) | lo;
            if (id == kScmiClkA55) g_rates[kScmiClkL3] = g_rates[id];
            m.wr32(kShmemLength, g_inject_short_len ? 4u : 8u);
            m.wr32(kShmemPayload, 0u);
        }
    }
    m.wr32(kShmemChanStatus, kShmemChanFree | (g_inject_chan_error ? kShmemChanError : 0u));
    return 0ULL;
}

int main() {
    // 1. Pinmux HIWORD_UPDATE leaves GPIO0_D0 (I2C6 RTC, bits [3:0]) untouched.
    CHECK((kGpio0dI2c0M2Mask & 0x000Fu) == 0u);
    CHECK(hiword_update(kGpio0dI2c0M2Val, kGpio0dI2c0M2Mask) == 0x0FF00330u);

    // 2. RK8602/RK8603 microvolt <-> VSEL conversions & bounds.
    uint8_t vsel = 0u;
    CHECK(rk8602_uv_to_vsel(550000u, vsel) && vsel == 8u && rk8602_vsel_to_uv(vsel) == 550000u);
    CHECK(rk8602_uv_to_vsel(675000u, vsel) && vsel == 28u && rk8602_vsel_to_uv(vsel) == 675000u);
    CHECK(rk8602_uv_to_vsel(725000u, vsel) && vsel == 36u && rk8602_vsel_to_uv(vsel) == 725000u);
    CHECK(rk8602_uv_to_vsel(762500u, vsel) && vsel == 42u && rk8602_vsel_to_uv(vsel) == 762500u);
    CHECK(rk8602_uv_to_vsel(762501u, vsel) && vsel == 43u); /* ceiling step: never undervolt */
    CHECK(rk8602_uv_to_vsel(850000u, vsel) && vsel == 56u && rk8602_vsel_to_uv(vsel) == 850000u);
    CHECK(rk8602_uv_to_vsel(925000u, vsel) && vsel == 68u && rk8602_vsel_to_uv(vsel) == 925000u);
    CHECK(rk8602_uv_to_vsel(987500u, vsel) && vsel == 78u && rk8602_vsel_to_uv(vsel) == 987500u);
    CHECK(rk8602_uv_to_vsel(1000000u, vsel) && vsel == 80u && rk8602_vsel_to_uv(vsel) == 1000000u);
    CHECK(!rk8602_uv_to_vsel(549999u, vsel));
    CHECK(!rk8602_uv_to_vsel(1000001u, vsel));
    CHECK(!rk8602_vsel_valid(0u) && !rk8602_vsel_valid(7u) && !rk8602_vsel_valid(89u) && !rk8602_vsel_valid(0xFFu));

    // 3. Up-only RK8602 rail state machine & failure cases.
    FakeI2cBus bus{};
    uint32_t final_uv = 0u;
    g_delay_total_us = 0u;
    CHECK(raise_rk8602_rail(bus, kRk8602Big0Addr, 1000000u, fake_delay_us, final_uv));
    CHECK(final_uv == 1000000u && bus.vsel == 80u && bus.writes == 1u && g_delay_total_us == 2000u);
    /* Requesting a lower voltage must NOT write or drop voltage. */
    CHECK(raise_rk8602_rail(bus, kRk8602Big0Addr, 850000u, fake_delay_us, final_uv));
    CHECK(final_uv == 1000000u && bus.vsel == 80u && bus.writes == 1u);
    /* Implausible initial reading rejected. */
    bus.vsel = 0xFFu;
    CHECK(!raise_rk8602_rail(bus, kRk8602Big0Addr, 1000000u, fake_delay_us, final_uv));
    /* Silent bus rejected. */
    bus.vsel = 40u;
    bus.silent = true;
    CHECK(!raise_rk8602_rail(bus, kRk8603Big1Addr, 925000u, fake_delay_us, final_uv));
    /* Readback mismatch rejected. */
    bus.silent = false;
    bus.corrupt_readback = true;
    CHECK(!raise_rk8602_rail(bus, kRk8603Big1Addr, 925000u, fake_delay_us, final_uv));

    // 4. Verified OPP lookups & boundary rejection.
    CpuOpp opp{};
    CHECK(lookup_a76_opp(2400u, opp) && opp.microvolts == 1000000u);
    CHECK(lookup_a76_opp(2016u, opp) && opp.microvolts == 925000u);
    CHECK(lookup_a76_opp(816u, opp) && opp.microvolts == 675000u);
    CHECK(!lookup_a76_opp(0u, opp) && !lookup_a76_opp(2500u, opp) && !lookup_a76_opp(1900u, opp));
    CHECK(lookup_a55_opp(1200u, opp) && opp.microvolts == 712500u);
    CHECK(lookup_a55_opp(1008u, opp) && opp.microvolts == 675000u);
    CHECK(!lookup_a55_opp(1416u, opp) && !lookup_a55_opp(1800u, opp) && !lookup_a55_opp(0u, opp));

    // 5. SCMI clock get_rate / set_rate + error handling.
    CHECK(scmi_make_header(0x14u, 0x05u, 7u) == (0x05u | (0x14u << 10) | (7u << 18)));
    FakeShmem shmem{};
    g_shmem = &shmem;
    shmem.wr32(kShmemChanStatus, kShmemChanFree);
    ScmiClockClient<FakeShmem, fake_doorbell> scmi{shmem};

    uint64_t hz = 0ULL;
    CHECK(scmi.get_rate(kScmiClkBig0, hz) && hz == 816000000ULL && g_last_fid == kScmiSmcId);
    CHECK(scmi.set_rate(kScmiClkA55, 1200000000ULL));
    CHECK(scmi.get_rate(kScmiClkA55, hz) && hz == 1200000000ULL);
    CHECK(scmi.get_rate(kScmiClkL3, hz) && hz == 1200000000ULL);
    CHECK(scmi.set_rate(kScmiClkBig0, 2400000000ULL));
    CHECK(scmi.set_rate(kScmiClkBig1, 2400000000ULL));
    CHECK(scmi.get_rate(kScmiClkBig0, hz) && hz == 2400000000ULL);
    /* Verify 64-bit upper word roundtrip (> 4 GHz). */
    CHECK(scmi.set_rate(kScmiClkBig1, 0x0000000112345678ULL));
    CHECK(scmi.get_rate(kScmiClkBig1, hz) && hz == 0x0000000112345678ULL);

    /* Negative SCMI cases: zero rate, busy channel, SMC error, channel error, short len, bad status. */
    CHECK(!scmi.set_rate(kScmiClkBig0, 0ULL));
    shmem.wr32(kShmemChanStatus, 0u);
    CHECK(!scmi.get_rate(kScmiClkBig0, hz));
    CHECK(!scmi.set_rate(kScmiClkBig0, 1200000000ULL));
    shmem.wr32(kShmemChanStatus, kShmemChanFree);

    g_smc_ret = ~0ULL;
    CHECK(!scmi.get_rate(kScmiClkBig0, hz));
    g_smc_ret = 0ULL;
    shmem.wr32(kShmemChanStatus, kShmemChanFree);

    g_inject_chan_error = true;
    CHECK(!scmi.get_rate(kScmiClkBig0, hz));
    g_inject_chan_error = false;
    shmem.wr32(kShmemChanStatus, kShmemChanFree);

    g_inject_short_len = true;
    CHECK(!scmi.get_rate(kScmiClkBig0, hz));
    CHECK(!scmi.set_rate(kScmiClkBig0, 1200000000ULL));
    g_inject_short_len = false;

    g_scmi_status = -2;
    CHECK(!scmi.get_rate(kScmiClkBig0, hz));
    CHECK(!scmi.set_rate(kScmiClkBig0, 1200000000ULL));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_rk3588_cpu_clk.cpp"
            src.write_text(cpp_src)
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_rk3588_cpu_clk_{tag}"
                subprocess.run(
                    [
                        "clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags,
                        f"-I{ROOT / 'malum-kext'}", str(src), "-o", str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)


if __name__ == "__main__":
    unittest.main()
