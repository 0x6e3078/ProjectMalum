"""Host unit tests for RK3588 ARM Mali-G610 MP4 (Valhall / CSF) protocol helpers."""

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


class TestRk3588MaliProto(unittest.TestCase):
    def test_mali_proto_helpers_debug_and_release(self) -> None:
        cpp_src = r"""
#include "rk3588_mali_proto.hpp"
using namespace ravyn::rk3588_mali;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)

int main() {
    // 1. Mali-G610 GPU_ID decoding (arch 10.8.6, product 7, r0p0 -> 0xA8670000)
    const uint32_t g610_r0p0 = 0xA8670000u;
    const auto d = decode_gpu_id(g610_r0p0);
    CHECK(d.arch_major == 10u && d.arch_minor == 8u && d.arch_rev == 6u);
    CHECK(d.prod_major == 7u && d.ver_major == 0u && d.ver_minor == 0u && d.ver_status == 0u);
    CHECK(is_mali_g610(g610_r0p0));
    CHECK(is_mali_g610(0xA8671012u));

    // Negative GPU_ID cases: dead bus, wrong arch, wrong product
    CHECK(!is_mali_g610(0u));
    CHECK(!is_mali_g610(0xFFFFFFFFu));
    CHECK(!is_mali_g610(0x90070000u)); // arch 9 != 10
    CHECK(!is_mali_g610(0xA8620000u)); // product 2 != 7

    // 2. MMU features (VA=48 bits, PA=40 bits -> 0x00002830) and L2 size (512 KiB -> shift 19)
    CHECK(mmu_va_bits(0x00002830u) == 48u);
    CHECK(mmu_pa_bits(0x00002830u) == 40u);
    CHECK(l2_cache_bytes(19u << 16) == 512u * 1024u);
    CHECK(l2_cache_bytes(0u) == 0u);
    CHECK(l2_cache_bytes(31u << 16) == 0u);

    // 3. Shader core mask popcount (RK3588 Mali-G610 MP4 has 4 cores, e.g. 0x55 or 0x0F)
    CHECK(popcount64(0x0000000000000055ULL) == 4u);
    CHECK(popcount64(0x000000000000000FULL) == 4u);
    CHECK(popcount64(0ULL) == 0u);
    CHECK(popcount64(0x8000000000000001ULL) == 2u);

    // 4. CRU GPU clock selectors, gates, resets & PMU PD_GPU register offsets (Linux v6.14)
    CHECK(kCruClkSel158 == 0x0578u && kCruClkSel159 == 0x057Cu);
    CHECK(kCruClkGate66 == 0x0908u && kCruSoftRst66 == 0x0B08u && kCruSoftRst67 == 0x0B0Cu);
    CHECK(gpu_clksel158_gpll_div(6u) == 0x00FF0005u);
    CHECK(gpu_clksel158_gpll_div(0u) == 0x00FF0005u); // invalid 0 -> safe /6 fallback
    CHECK(gpu_clksel159_stacks_div(1u) == 0x001F0000u);
    CHECK(gpu_clksel159_stacks_div(2u) == 0x001F0001u);
    CHECK(hiword_update(0u, kGpuClkGate66Mask) == 0x00D20000u);
    CHECK(hiword_update(0u, kPdGpuPwrMask) == 0x00010000u);
    CHECK(kIrqJobIntid == 124u && kIrqMmuIntid == 125u && kIrqGpuIntid == 126u);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_mali.cpp"
            src.write_text(cpp_src)
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_mali_{tag}"
                subprocess.run(
                    [
                        "clang++",
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{ROOT / 'malum-kext'}",
                        str(src),
                        "-o",
                        str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)


if __name__ == "__main__":
    unittest.main()
