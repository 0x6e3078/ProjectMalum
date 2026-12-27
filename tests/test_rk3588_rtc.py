"""Host unit tests for RK3588 HYM8563 I2C6 RTC protocol helpers."""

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


class TestRk3588RtcHym8563(unittest.TestCase):
    def test_hym8563_roundtrip_and_error_cases_debug_and_release(self) -> None:
        cpp_src = r"""
#include <cstdint>
#include "rk3588_rtc_hym8563.hpp"

using namespace malum::rk3588_rtc;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)

struct FakeBus {
    uint8_t regs[16]{};
    bool silent = false;
    bool inject_rollover = false;
    bool read(uint8_t dev, uint8_t reg, uint8_t &val) noexcept {
        if (silent || dev != 0x51u || reg >= 16u) return false;
        val = regs[reg];
        if (inject_rollover && reg == 0x02u) {
            /* Simulate seconds rolling over 0x59 -> 0x00 on the consistency re-read. */
            inject_rollover = false;
            regs[0x02u] = 0x00u;
            regs[0x03u] = 0x01u;
        }
        return true;
    }
    bool write(uint8_t dev, uint8_t reg, uint8_t val) noexcept {
        if (silent || dev != 0x51u || reg >= 16u) return false;
        regs[reg] = val;
        return true;
    }
};

int main() {
    // 1. Known calendar dates including leap years (2000, 2024, 2028) and 2026-12-27
    CHECK(days_since_1970(2000u, 1u, 1u) == 10957u);
    CHECK(days_since_1970(2000u, 3u, 1u) == 10957u + 31u + 29u);
    CHECK(days_since_1970(2024u, 2u, 29u) == 19782u);
    CHECK(days_since_1970(2026u, 12u, 27u) == 20814u);

    // 2. Roundtrip write + read across multiple epochs (including leap day & year boundary)
    FakeBus bus{};
    Hym8563<FakeBus> chip{bus};
    const uint32_t epochs[] = {
        946684800u,  /* 2000-01-01 00:00:00 */
        1709251199u, /* 2024-02-29 23:59:59 */
        1798397255u, /* 2026-12-27 18:47:35 */
        2000000000u, /* 2033-05-18 03:33:20 */
        4102444799u, /* 2099-12-31 23:59:59 */
    };
    for (uint32_t e : epochs) {
        CHECK(chip.write(e));
        CHECK((bus.regs[0x00u] & (1u << 5)) == 0u); /* oscillator running */
        uint32_t got = 0u;
        CHECK(chip.read(got) == Hym8563<FakeBus>::Status::Ok);
        CHECK(got == e);
    }

    // 3. Rollover retry recovers cleanly
    CHECK(chip.write(1798397279u)); /* :59 */
    bus.regs[0x02u] = 0x59u;
    bus.regs[0x03u] = 0x00u;
    bus.inject_rollover = true;
    uint32_t rolled = 0u;
    CHECK(chip.read(rolled) == Hym8563<FakeBus>::Status::Ok);
    CHECK((rolled % 60u) == 0u);

    // 4. Negative cases: VL bit set -> Stopped, invalid BCD -> Stopped, silent bus -> Silent
    bus.regs[0x02u] |= 0x80u;
    CHECK(chip.read(rolled) == Hym8563<FakeBus>::Status::Stopped);
    bus.regs[0x02u] = 0x0Au; /* invalid BCD nibble */
    CHECK(chip.read(rolled) == Hym8563<FakeBus>::Status::Stopped);
    bus.silent = true;
    CHECK(chip.read(rolled) == Hym8563<FakeBus>::Status::Silent);
    CHECK(!chip.write(1798397255u));

    // 5. Out-of-range epochs rejected
    bus.silent = false;
    CHECK(!chip.write(0u));
    CHECK(!chip.write(946684799u));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_rtc_hym8563.cpp"
            src.write_text(cpp_src)
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_rtc_hym8563_{tag}"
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
