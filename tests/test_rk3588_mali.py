"""Host unit tests for RK3588 ARM Mali-G610 MP4 (Valhall / CSF) protocol helpers."""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "malum-xlate"))


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    return env


def _compile_and_run_cpp(cpp_src: str, name: str, extra_args: list[str] | None = None) -> None:
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / f"{name}.cpp"
        src.write_text(cpp_src)
        for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
            exe = Path(td) / f"{name}_{tag}"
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
            subprocess.run([str(exe), *(extra_args or [])], env=_clean_env(), check=True)


class TestRk3588MaliProto(unittest.TestCase):
    def test_mali_proto_helpers_debug_and_release(self) -> None:
        cpp_src = r"""
#include "rk3588_mali_proto.hpp"
using namespace malum::rk3588_mali;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)

int main() {
    // 1. Mali-G610 GPU_ID decoding (arch 10.8.6, product 7, r0p0 -> 0xA8670000)
    const uint32_t g610_r0p0 = 0xA8670000u;
    const auto d = decode_gpu_id(g610_r0p0);
    CHECK(d.arch_major == 10u && d.arch_minor == 8u && d.arch_rev == 6u);
    CHECK(d.prod_major == 7u && d.ver_major == 0u && d.ver_minor == 0u && d.ver_status == 0u);
    CHECK(is_mali_g610(g610_r0p0));
    CHECK(is_mali_g610(0xA8670005u));

    // Negative GPU_ID cases: dead bus, wrong arch, wrong product
    CHECK(!is_mali_g610(0u));
    CHECK(!is_mali_g610(0xFFFFFFFFu));
    CHECK(!is_mali_g610(0x90070000u));
    CHECK(!is_mali_g610(0xA8620000u));

    // 2. MMU features (VA=48 bits, PA=40 bits -> 0x00002830) and L2 size (256 KiB -> shift 18)
    CHECK(mmu_va_bits(0x00002830u) == 48u);
    CHECK(mmu_pa_bits(0x00002830u) == 40u);
    CHECK(l2_cache_bytes(18u << 16) == 256u * 1024u);
    CHECK(l2_cache_bytes(0u) == 0u);
    CHECK(l2_cache_bytes(31u << 16) == 0u);

    // 3. Shader core mask popcount (RK3588 silicon reports 0x50005 -> 4 cores)
    CHECK(popcount64(0x0000000000050005ULL) == 4u);
    CHECK(popcount64(0ULL) == 0u);
    CHECK(popcount64(0x8000000000000001ULL) == 2u);

    // 4. CRU GPU clock selectors, gates, resets & PMU PD_GPU register offsets (Linux v6.14)
    CHECK(kCruClkSel158 == 0x0578u && kCruClkSel159 == 0x057Cu);
    CHECK(kCruClkGate66 == 0x0908u && kCruSoftRst66 == 0x0B08u && kCruSoftRst67 == 0x0B0Cu);
    CHECK(gpu_clksel158_gpll_div(6u) == 0x00FF0005u);
    CHECK(gpu_clksel158_gpll_div(0u) == 0x00FF0005u);
    CHECK(gpu_clksel158_mux_div(1u, 2u) == 0x00FF0021u); /* CPLL / 2 = 750 MHz */
    CHECK(gpu_clksel158_mux_div(4u, 1u) == 0x00FF0080u); /* SPLL / 1 = 702 MHz */
    CHECK(select_gpu_opp(198u).div == 6u && select_gpu_opp(198u).mux == 0u);
    CHECK(select_gpu_opp(594u).div == 2u && select_gpu_opp(594u).mux == 0u);
    CHECK(select_gpu_opp(702u).div == 1u && select_gpu_opp(702u).mux == 4u);
    CHECK(select_gpu_opp(750u).div == 2u && select_gpu_opp(750u).mux == 1u);
    CHECK(select_gpu_opp(9999u).mhz == 594u); /* unknown MHz falls back to safe 594 MHz */
    CHECK(gpu_clksel159_stacks_div(1u) == 0x001F0000u);
    CHECK(gpu_clksel159_stacks_div(2u) == 0x001F0001u);
    CHECK(hiword_update(0u, kGpuClkGate66Mask) == 0x00D20000u);
    CHECK(hiword_update(0u, kPdGpuPwrMask) == 0x00010000u);
    CHECK(kIrqJobIntid == 124u && kIrqMmuIntid == 125u && kIrqGpuIntid == 126u);
    return 0;
}
"""
        _compile_and_run_cpp(cpp_src, "test_mali")

    def test_mali_lpae_and_csf_parser_debug_and_release(self) -> None:
        cpp_src = r"""
#include <cstdio>
#include <cstring>
#include <vector>
#include "rk3588_mali_fw_proto.hpp"
using namespace malum::rk3588_mali;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)

static void put_le32(std::vector<uint8_t> &b, size_t off, uint32_t v) {
    b[off] = static_cast<uint8_t>(v & 0xFFu);
    b[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    b[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    b[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

static std::vector<uint8_t> make_synthetic_fw(uint32_t shared_flags, uint32_t shared_va, bool bad_magic = false,
                                              bool unknown_req_entry = false) {
    std::vector<uint8_t> b(1024u, 0u);
    const uint32_t hdr_sz = unknown_req_entry ? 80u : 72u;
    put_le32(b, 0u, bad_magic ? 0xDEADBEEFu : kCsfFwMagic);
    b[4u] = 3u;
    b[5u] = 0u;
    put_le32(b, 8u, 0x01050000u);
    put_le32(b, 16u, hdr_sz);

    // Entry 0: PROT section (must be ignored)
    put_le32(b, 20u, kCsfFwEntryIface | (24u << 8));
    put_le32(b, 24u, kFwIfaceRd | kFwIfaceWr | kFwIfaceCacheCached | kFwIfaceProt);
    put_le32(b, 28u, 0x03000000u);
    put_le32(b, 32u, 0x03040000u);
    put_le32(b, 36u, 0u);
    put_le32(b, 40u, 0u);

    // Entry 1: SHARED section at 0x04000000
    put_le32(b, 44u, kCsfFwEntryIface | (24u << 8));
    put_le32(b, 48u, shared_flags);
    put_le32(b, 52u, shared_va);
    put_le32(b, 56u, shared_va + 0x10000u);
    put_le32(b, 60u, 256u);
    put_le32(b, 64u, 512u);

    // Entry 2: optional unknown entry (or non-optional if unknown_req_entry)
    if (unknown_req_entry) {
        put_le32(b, 68u, 0x77u | (12u << 8));
    } else {
        put_le32(b, 68u, 0x77u | (4u << 8) | kCsfFwEntryOptional);
    }
    return b;
}

int main(int argc, char **argv) {
    // 1. AArch64 4 KiB 4-level LPAE indices & descriptors
    CHECK(lpae_level_index(0x0000000004001000ULL, 0u) == 0u);
    CHECK(lpae_level_index(0x0000000004001000ULL, 1u) == 0u);
    CHECK(lpae_level_index(0x0000000004001000ULL, 2u) == 32u);
    CHECK(lpae_level_index(0x0000000004001000ULL, 3u) == 1u);
    CHECK(lpae_table_desc(0x55201000ULL) == 0x55201003ULL);

    const uint64_t pte_code = lpae_page_desc(0x55080000ULL, false, true, false);
    CHECK((pte_code & 0x3ULL) == 0x3ULL);
    CHECK(((pte_code >> 2) & 7ULL) == 1ULL);      // WB cached (index 1)
    CHECK(((pte_code >> 6) & 3ULL) == 3ULL);      // RO
    CHECK(((pte_code >> 8) & 3ULL) == 3ULL);      // IS
    CHECK((pte_code & (1ULL << 10)) != 0ULL);     // AF
    CHECK((pte_code & (1ULL << 11)) != 0ULL);     // nG
    CHECK((pte_code & ((1ULL << 53) | (1ULL << 54))) == 0ULL); // executable

    const uint64_t pte_shared = lpae_page_desc(0x55160000ULL, true, false, true);
    CHECK(((pte_shared >> 2) & 7ULL) == 0ULL);    // NC uncached (index 0)
    CHECK(((pte_shared >> 6) & 3ULL) == 1ULL);    // RW
    CHECK(((pte_shared >> 8) & 3ULL) == 2ULL);    // OS
    CHECK((pte_shared & (1ULL << 11)) != 0ULL);   // nG
    CHECK((pte_shared & ((1ULL << 53) | (1ULL << 54))) == ((1ULL << 53) | (1ULL << 54))); // PXN|UXN

    CHECK(make_as_transcfg_aarch64_4k(48u, false) == 0x420001C6ULL);
    CHECK(make_as_transcfg_aarch64_4k(48u, true) == 0x620001C6ULL);
    CHECK(kAsMemattrNonCoherent == 0x8F4CULL);
    CHECK(mmu_as_reg(0u, kAsTranscfgLo) == 0x2430u);

    // 2. Positive & negative synthetic CSF firmware parsing
    CsfFwParsed parsed{};
    const uint32_t good_shared_flags = kFwIfaceRd | kFwIfaceWr | (2u << 3) | kFwIfaceShared | kFwIfaceZero;
    auto fw_ok = make_synthetic_fw(good_shared_flags, kCsfMcuSharedVa);
    CHECK(parse_csf_fw_image(fw_ok.data(), fw_ok.size(), parsed));
    CHECK(parsed.section_count == 1u && parsed.shared_index == 0);
    CHECK(parsed.sections[0].va_start == kCsfMcuSharedVa);

    // Bad magic rejected
    auto fw_bad_magic = make_synthetic_fw(good_shared_flags, kCsfMcuSharedVa, true, false);
    CHECK(!parse_csf_fw_image(fw_bad_magic.data(), fw_bad_magic.size(), parsed));

    // Shared VA without SHARED flag rejected
    auto fw_no_shared = make_synthetic_fw(kFwIfaceRd | kFwIfaceWr, kCsfMcuSharedVa);
    CHECK(!parse_csf_fw_image(fw_no_shared.data(), fw_no_shared.size(), parsed));

    // Unaligned VA rejected
    auto fw_unaligned = make_synthetic_fw(good_shared_flags, kCsfMcuSharedVa + 0x100u);
    CHECK(!parse_csf_fw_image(fw_unaligned.data(), fw_unaligned.size(), parsed));

    // Unknown non-optional entry rejected
    auto fw_unk_req = make_synthetic_fw(good_shared_flags, kCsfMcuSharedVa, false, true);
    CHECK(!parse_csf_fw_image(fw_unk_req.data(), fw_unk_req.size(), parsed));

    // Optional real arch10.8 mali_csffw.bin verification when path is passed
    if (argc > 1) {
        FILE *f = std::fopen(argv[1], "rb");
        CHECK(f != nullptr);
        std::fseek(f, 0, SEEK_END);
        const long sz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        CHECK(sz > 20 && sz <= static_cast<long>(kMaliFwStageMaxBytes));
        std::vector<uint8_t> real_fw(static_cast<size_t>(sz));
        CHECK(std::fread(real_fw.data(), 1u, real_fw.size(), f) == real_fw.size());
        std::fclose(f);

        CHECK(parse_csf_fw_image(real_fw.data(), real_fw.size(), parsed));
        CHECK(parsed.section_count == 7u && parsed.shared_index == 6);
        uint32_t total_va = 0u;
        for (uint32_t i = 0u; i < parsed.section_count; ++i) {
            total_va += parsed.sections[i].va_end - parsed.sections[i].va_start;
        }
        CHECK(total_va == 896u * 1024u);
        CHECK(parsed.sections[parsed.shared_index].va_start == kCsfMcuSharedVa);
    }
    return 0;
}
"""
        real_fw = ROOT / "build/downloads/mali-fw/mali_csffw.bin"
        extra = [str(real_fw)] if real_fw.is_file() else []
        _compile_and_run_cpp(cpp_src, "test_mali_fw", extra)

    def test_inject_mali_fw_uboot_cmd(self) -> None:
        import build_rk3588_sd_image as sd_img

        base = "pci enum\nusb start\nbooti 0x28000000 - ${fdtcontroladdr}\n"
        out = sd_img.inject_mali_fw_uboot_cmd(base, "mali_csffw.bin", 282624)
        self.assertIn("fatload mmc 1:1 0x55000000 mali_csffw.bin", out)
        self.assertIn('test "${filesize}" != "45000"', out)
        self.assertLess(out.index("mali_csffw.bin"), out.index("booti 0x28000000"))

        with self.assertRaises(ValueError):
            sd_img.inject_mali_fw_uboot_cmd(base, "../bad.bin", 1024)
        with self.assertRaises(ValueError):
            sd_img.inject_mali_fw_uboot_cmd(base, "mali_csffw.bin", sd_img.MALI_FW_MAX_BYTES + 1)
        with self.assertRaises(ValueError):
            sd_img.inject_mali_fw_uboot_cmd("pci enum\n", "mali_csffw.bin", 1024)

    def test_mali_csf_v10_encoders_and_valhall_shader_debug_and_release(self) -> None:
        cpp_src = r"""
#include <cstdlib>
#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_fw_proto.hpp"
using namespace malum::rk3588_mali;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)

int main(int argc, char **argv) {
    // 1. Low-DRAM apertures must be strictly non-overlapping and page-aligned
    CHECK((kMaliAs0PtPhys & 0xFFFu) == 0ULL);
    CHECK(kMaliAs0PtPhys + kMaliAs0PtBytes == kMaliAs1PtPhys);
    CHECK(kMaliAs1PtPhys + kMaliAs1PtBytes == kMaliCsg0SuspendPhys);
    CHECK(kMaliCsg0SuspendPhys + kMaliCsg0SuspendMaxBytes == kMaliCs0IoPhys);
    CHECK(kMaliCs0IoPhys + kMaliCs0IoBytes <= kMaliWorkPhys);

    // 2. CSG/CS config helpers
    CHECK(make_csg_ep_req(4u, 4u, 1u, 0u) == 0x00010404u);
    CHECK(make_csg_ep_req(4u, 4u, 1u, 15u) == 0xF0010404u);
    CHECK(make_cs_config(0u, 1u) == 0x00000100u);
    CHECK(make_cs_config(3u, 7u) == 0x00000703u);

    // 3. CSF v10 64-bit instruction encodings (Mesa v10.xml)
    CHECK(cs_req_resource(true, false, false, false) == 0x2200000000000001ULL);
    CHECK(cs_req_resource(true, true, true, true) == 0x220000000000000FULL);
    CHECK(cs_set_sb_entry(0u, 0u) == 0x1700000000000000ULL);
    CHECK(cs_set_sb_entry(2u, 5u) == 0x1700000000000052ULL);
    CHECK(cs_move48(kSrSpd0, 0x0000000010210000ULL) == 0x0110000010210000ULL);
    CHECK(cs_move32(kSrFau0 + 1u, 0x01000000u) == 0x0209000001000000ULL);
    CHECK(cs_run_compute(1u, 0u) == 0x0400000000000001ULL);
    CHECK(cs_run_compute(4u, 2u, 1u, 2u, 3u, 1u) == 0x0400790000008004ULL);
    CHECK(cs_wait(1u << 1) == 0x0300000000020000ULL);
    CHECK(cs_flush_cache2(3u, 3u, 2u, 1u << 0, 40u, 1u) == 0x2401280000010233ULL);
    CHECK(cs_sync_add64(0u, 0u, 44u, 42u, 0u) == 0x33002A2C00000000ULL);
    CHECK(cs_sync_add64(2u, 1u << 1, 44u, 42u, 2u) == 0x33022A2C00020004ULL);

    // 4. Compute descriptors (Workgroup Size, SPD, TSD)
    CHECK(pack_wg_size(16u, 1u, 1u) == 0x0000000Fu);
    CHECK(pack_wg_size(8u, 4u, 2u, true) == (0x80000000u | 7u | (3u << 10) | (1u << 20)));

    const auto spd = make_compute_spd(0x0000000010200000ULL, static_cast<uint16_t>(1u << 12));
    CHECK(spd.words[0] == 0x18u);
    CHECK(spd.words[1] == 0x1000u);
    CHECK(spd.words[2] == 0x10200000u && spd.words[3] == 0u);

    const auto tsd = make_empty_tsd();
    CHECK(tsd.words[0] == 0u && tsd.words[1] == 31u);

    // 5. Differential check of Valhall Gen 10 shader qwords against Mesa asm.py when supplied
    if (argc == 9) {
        for (int i = 0; i < 8; ++i) {
            const uint64_t expected = std::strtoull(argv[i + 1], nullptr, 16);
            CHECK(kValhallTestComputeShader[i] == expected);
        }
    }
    return 0;
}
"""
        extra: list[str] = []
        valhall_dir = ROOT / "build/graphics/mesa/src/panfrost/compiler/bifrost/valhall"
        if (valhall_dir / "asm.py").is_file():
            sys.path.insert(0, str(valhall_dir))
            try:
                import asm as valhall_asm

                src_lines = [
                    "IADD.u32 r2, r60, r60",
                    "IADD.u32 r2, r2, r2",
                    "IADD_IMM.i32 r0, r60, #0x524B0000",
                    "IADD.u32 r4, u0.w0, r2",
                    "MOV.i32 r5, u0.w1",
                    "STORE.i32.slot0 @r0, [r4:r5], offset:0",
                    "NOP.wait0",
                    "NOP.end",
                ]
                extra = [f"{valhall_asm.parse_asm(line):016x}" for line in src_lines]
            finally:
                sys.path.remove(str(valhall_dir))
        _compile_and_run_cpp(cpp_src, "test_mali_csf", extra)

    def test_mali_uapi_and_opcode_allowlist_debug_and_release(self) -> None:
        cpp_src = r"""
#include "rk3588_mali_uapi.h"
#include "v3d_jobs.h"
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)

int main() {
    // 1. Selector namespace must never overlap V3D selectors (0..22)
    CHECK(static_cast<uint32_t>(MALUM_MALI_GET_INFO) > static_cast<uint32_t>(MALUM_SUBMIT_CSD2));
    CHECK(static_cast<uint32_t>(MALUM_MALI_BO_HANDLE_BASE) < static_cast<uint32_t>(MALUM_FB_PRIMARY));

    // 2. Positive allowlist checks (all 14 permitted Valhall v10 opcodes)
    const uint32_t allowed[] = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 11u, 23u, 34u, 36u};
    for (uint32_t op : allowed) {
        CHECK(malum_mali_csf_op_allowed(static_cast<uint64_t>(op) << 56) == 1);
    }

    // 3. Negative checks: control flow, raw mem, sync, protm, unknown opcodes MUST be rejected
    const uint32_t denied[] = {10u, 12u, 16u, 17u, 20u, 21u, 22u, 25u, 32u, 33u, 37u, 38u, 39u, 41u, 51u, 52u, 53u, 255u};
    for (uint32_t op : denied) {
        CHECK(malum_mali_csf_op_allowed(static_cast<uint64_t>(op) << 56) == 0);
    }

    // 4. Exhaustive count check over all 256 8-bit opcodes
    uint32_t total_allowed = 0u;
    for (uint32_t op = 0u; op < 256u; ++op) {
        if (malum_mali_csf_op_allowed(static_cast<uint64_t>(op) << 56)) ++total_allowed;
    }
    CHECK(total_allowed == 14u);

    // 5. Regression: Valhall v10 has 8 scoreboard slots (CS_MAX_SB_COUNT=8); slots >= 8 must fail
    CHECK(malum_mali_csf_op_allowed((3ULL << 56) | (0x00FFULL << 16)) == 1);
    CHECK(malum_mali_csf_op_allowed((3ULL << 56) | (0xFFFFULL << 16)) == 0);
    CHECK(malum_mali_csf_op_allowed((23ULL << 56) | 7ULL | (7ULL << 4)) == 1);
    CHECK(malum_mali_csf_op_allowed((23ULL << 56) | 8ULL) == 0);
    CHECK(malum_mali_csf_op_allowed((36ULL << 56) | (0x00FFULL << 16) | (7ULL << 48)) == 1);
    CHECK(malum_mali_csf_op_allowed((36ULL << 56) | (0x0100ULL << 16) | (1ULL << 48)) == 0);
    CHECK(malum_mali_csf_op_allowed((36ULL << 56) | (0x0001ULL << 16) | (8ULL << 48)) == 0);
    // 6. Per-BO sync-mask submit ABI
    CHECK(sizeof(MalumMaliCsfSubmit) == 2200u);
    CHECK(MALUM_MALI_SUBMIT_F_SYNC_MASKS == 1u);
    return 0;
}
"""
        _compile_and_run_cpp(cpp_src, "test_mali_uapi")

    def test_mali_comp_abi_and_compiled_valhall_programs(self) -> None:
        gen_hdr = ROOT / "build/graphics/out-mali/generated/malum_mali_programs.h"
        has_gen = gen_hdr.is_file()
        cpp_src = (
            '#include "mali_comp_abi.h"\n'
            + ('#include "malum_mali_programs.h"\n' if has_gen else "")
            + r"""
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)
int main() {
    CHECK(sizeof(MaliClearBgra8Args) % 8u == 0u);
    CHECK(sizeof(MaliClearRgba16fArgs) % 8u == 0u);
    CHECK(sizeof(MaliBlit16fToBgra8Args) % 8u == 0u);
    CHECK(sizeof(MaliQuadArgs) % 8u == 0u);
    CHECK(sizeof(MaliQuad2Args) % 8u == 0u);
    CHECK(sizeof(MaliGlassArgs) % 8u == 0u && sizeof(MaliGlassArgs) <= 256u);
    CHECK(sizeof(MaliVcmArgs) % 8u == 0u && sizeof(MaliVcmArgs) <= 256u);
    CHECK(sizeof(MaliBlurArgs) % 8u == 0u && sizeof(MaliBlurArgs) <= 256u);
    const uint32_t bcfg = mali_pack_blend_cfg(MALI_BLEND_STATE, 4u, 5u, 0u, 1u, 5u, 0u);
    CHECK(((bcfg >> 22u) & 0xFu) == MALI_BLEND_STATE);
    CHECK((bcfg & 0xFu) == 4u && ((bcfg >> 4u) & 0xFu) == 5u && ((bcfg >> 11u) & 0xFu) == 1u);
"""
            + (
                r"""
    const MaliCompiledProgram *progs[15] = {
        &k_mali_clear_bgra8_prog,
        &k_mali_clear_rgba16f_prog,
        &k_mali_blit_16f_to_bgra8_prog,
        &k_mali_quad_bgra8_prog,
        &k_mali_quad_rgba16f_prog,
        &k_mali_quad_ext_bgra8_prog,
        &k_mali_quad_ext_rgba16f_prog,
        &k_mali_quad2_bgra8_prog,
        &k_mali_quad2_rgba16f_prog,
        &k_mali_glass_bgra8_prog,
        &k_mali_glass_rgba16f_prog,
        &k_mali_vcm_bgra8_prog,
        &k_mali_vcm_rgba16f_prog,
        &k_mali_blur_bgra8_prog,
        &k_mali_blur_rgba16f_prog,
    };
    const uint32_t exp_fau[15] = {
        sizeof(MaliClearBgra8Args) / 8u,
        sizeof(MaliClearRgba16fArgs) / 8u,
        sizeof(MaliBlit16fToBgra8Args) / 8u,
        sizeof(MaliQuadArgs) / 8u,
        sizeof(MaliQuadArgs) / 8u,
        sizeof(MaliQuadArgs) / 8u,
        sizeof(MaliQuadArgs) / 8u,
        sizeof(MaliQuad2Args) / 8u,
        sizeof(MaliQuad2Args) / 8u,
        sizeof(MaliGlassArgs) / 8u,
        sizeof(MaliGlassArgs) / 8u,
        sizeof(MaliVcmArgs) / 8u,
        sizeof(MaliVcmArgs) / 8u,
        sizeof(MaliBlurArgs) / 8u,
        sizeof(MaliBlurArgs) / 8u,
    };
    uint32_t total_code_bytes = 0u;
    for (int i = 0; i < 15; ++i) {
        CHECK(progs[i]->code != nullptr && progs[i]->qwords >= 16u);
        CHECK(progs[i]->tls_size == 0u);
        CHECK(progs[i]->preload == 0x3000u);
        CHECK(progs[i]->reg_alloc == 0u || progs[i]->reg_alloc == 2u);
        CHECK(progs[i]->fau_slots == exp_fau[i]);
        CHECK(progs[i]->wg_x == 16u && progs[i]->wg_y == 8u && progs[i]->wg_z == 1u);
        total_code_bytes = (total_code_bytes + progs[i]->qwords * 8u + 63u) & ~63u;
    }
    CHECK(total_code_bytes <= 262144u);
"""
                if has_gen
                else ""
            )
            + "    return 0;\n}\n"
        )
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_mali_comp.cpp"
            src.write_text(cpp_src)
            inc_flags = [f"-I{ROOT / 'malum-metal/mali'}"]
            if has_gen:
                inc_flags.append(f"-I{gen_hdr.parent}")
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_mali_comp_{tag}"
                subprocess.run(
                    ["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags, *inc_flags, str(src), "-o", str(exe)],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_mfws_mali_quad_extractor_debug_and_release(self) -> None:
        cpp_src = r"""
#include <cmath>
#include "mfws_mali.h"
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)
static bool nearf(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

int main() {
    // 1. 4-vertex strip, normalized UV, clipped on left/top
    struct mfws_vertex strip[4] = {
        {10.0f, 20.0f, 0.0f, 0.0f, 0, 0, 1.0f, 0.5f, 0.25f, 1.0f},
        {110.0f, 20.0f, 1.0f, 0.0f, 0, 0, 1.0f, 0.5f, 0.25f, 1.0f},
        {10.0f, 70.0f, 0.0f, 1.0f, 0, 0, 1.0f, 0.5f, 0.25f, 1.0f},
        {110.0f, 70.0f, 1.0f, 1.0f, 0, 0, 1.0f, 0.5f, 0.25f, 1.0f},
    };
    MaliRectQuad q{};
    CHECK(mfws_mali_extract_quad(strip, nullptr, 4u, 1, 1, 200u, 100u, 1, 1920u, 1080u, 20, 30, 100, 60, &q) == 1);
    CHECK(q.x0 == 20u && q.y0 == 30u && q.w == 80u && q.h == 30u);
    CHECK(nearf(q.du_dx, 2.0f) && nearf(q.dv_dy, 2.0f));
    CHECK(nearf(q.u0, 21.0f) && nearf(q.v0, 21.0f));

    // 2. 6-vertex triangle list, unnormalized 1:1 fullscreen 1920x1080
    struct mfws_vertex tris[6] = {
        {0, 0, 0, 0, 0, 0, 1, 1, 1, 1}, {1920, 0, 1920, 0, 0, 0, 1, 1, 1, 1},
        {0, 1080, 0, 1080, 0, 0, 1, 1, 1, 1}, {1920, 0, 1920, 0, 0, 0, 1, 1, 1, 1},
        {1920, 1080, 1920, 1080, 0, 0, 1, 1, 1, 1}, {0, 1080, 0, 1080, 0, 0, 1, 1, 1, 1},
    };
    CHECK(mfws_mali_extract_quad(tris, nullptr, 6u, 0, 1, 1920u, 1080u, 0, 1920u, 1080u, 0, 0, 1920, 1080, &q) == 1);
    CHECK(q.x0 == 0u && q.y0 == 0u && q.w == 1920u && q.h == 1080u);
    CHECK(nearf(q.u0, 0.5f) && nearf(q.v0, 0.5f) && nearf(q.du_dx, 1.0f) && nearf(q.dv_dy, 1.0f));

    // 3. Fully clipped away -> returns 2 (no-op)
    CHECK(mfws_mali_extract_quad(strip, nullptr, 4u, 1, 1, 200u, 100u, 1, 1920u, 1080u, 200, 200, 300, 300, &q) == 2);

    // 4. Negative: rotated UVs MUST be rejected (returns 0)
    struct mfws_vertex rot[4] = {
        {0, 0, 0, 1, 0, 0, 1, 1, 1, 1}, {10, 0, 0, 0, 0, 0, 1, 1, 1, 1},
        {0, 10, 1, 1, 0, 0, 1, 1, 1, 1}, {10, 10, 1, 0, 0, 0, 1, 1, 1, 1},
    };
    CHECK(mfws_mali_extract_quad(rot, nullptr, 4u, 1, 1, 10u, 10u, 1, 100u, 100u, 0, 0, 100, 100, &q) == 0);

    // 5. Dual-UV extraction (normalized tex0 + pixel-coord tex1 mask) & rotated u1 rejection
    struct mfws_vertex dual[4] = {
        {10.0f, 20.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1, 1, 1, 1},
        {110.0f, 20.0f, 1.0f, 0.0f, 50.0f, 0.0f, 1, 1, 1, 1},
        {10.0f, 70.0f, 0.0f, 1.0f, 0.0f, 25.0f, 1, 1, 1, 1},
        {110.0f, 70.0f, 1.0f, 1.0f, 50.0f, 25.0f, 1, 1, 1, 1},
    };
    CHECK(mfws_mali_extract_quad2(dual, nullptr, 4u, 1, 1, 200u, 100u, 1, 1, 50u, 25u, 0,
                                  1920u, 1080u, 20, 30, 100, 60, &q) == 1);
    CHECK(nearf(q.du1_dx, 0.5f) && nearf(q.dv1_dy, 0.5f));
    CHECK(nearf(q.u1, 5.25f) && nearf(q.v1, 5.25f));
    dual[1].u1 = 0.0f; /* mismatched right-edge u1 must fail closed */
    CHECK(mfws_mali_extract_quad2(dual, nullptr, 4u, 1, 1, 200u, 100u, 1, 1, 50u, 25u, 0,
                                  1920u, 1080u, 20, 30, 100, 60, &q) == 0);

    // 6. Negative: per-vertex color gradient MUST be rejected (returns 0)
    strip[1].r = 0.0f;
    CHECK(mfws_mali_extract_quad(strip, nullptr, 4u, 1, 0, 0u, 0u, 0, 1920u, 1080u, 0, 0, 1920, 1080, &q) == 0);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_mfws_mali_quad.cpp"
            src.write_text(cpp_src)
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_mfws_mali_quad_{tag}"
                subprocess.run(
                    [
                        "clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags,
                        f"-I{ROOT / 'malum-metal/mali'}", f"-I{ROOT / 'malum-metal/compositor'}",
                        str(src), "-o", str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_iokit_probe_rk3588_mali_macro(self) -> None:
        c_src = r"""
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "v3d_jobs.h"
typedef unsigned int mach_port_t;
typedef int kern_return_t;
#define KERN_SUCCESS 0
static MalumGpuInfo g_info;
static kern_return_t IOConnectCallStructMethod(mach_port_t c, uint32_t sel, const void *in, size_t in_sz,
                                               void *out, size_t *out_sz) {
    (void)c; (void)in; (void)in_sz;
    if (sel != MALUM_GPU_INFO || !out || !out_sz || *out_sz < sizeof(MalumGpuInfo)) return -1;
    memcpy(out, &g_info, sizeof(MalumGpuInfo));
    *out_sz = sizeof(MalumGpuInfo);
    return KERN_SUCCESS;
}
static kern_return_t IOConnectCallScalarMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t in_cnt,
                                               uint64_t *out, uint32_t *out_cnt) {
    (void)c; (void)in; (void)in_cnt;
    if (sel != MALUM_QUERY_QUEUE || !out || !out_cnt) return -1;
    memset(out, 0, (size_t)(*out_cnt) * sizeof(uint64_t));
    return KERN_SUCCESS;
}
#include "iokit_probe.h"
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)
int main(void) {
    MalumGpuInfo info;
    memset(&g_info, 0, sizeof(g_info));
    g_info.board_rev = 0x3588u;
    /* Valid RK3588 Mali accelerator identity: board_rev=0x3588, zero V3D fields */
    CHECK(malum_probe_gpu(1u, &info) == 1);
    /* Wrong board_rev rejected */
    g_info.board_rev = 0x2712u;
    CHECK(malum_probe_gpu(1u, &info) == 0);
    /* Non-zero V3D version rejected under MALUM_RK3588_MALI_METAL */
    g_info.board_rev = 0x3588u;
    g_info.ver = 71u;
    CHECK(malum_probe_gpu(1u, &info) == 0);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_iokit_probe.c"
            exe = Path(td) / "test_iokit_probe"
            src.write_text(c_src)
            subprocess.run(
                [
                    "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-DMALUM_RK3588_MALI_METAL=1",
                    f"-I{ROOT / 'malum-kext'}",
                    f"-I{ROOT / 'malum-metal/v3d'}",
                    str(src), "-o", str(exe),
                ],
                env=_clean_env(),
                check=True,
            )
            subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_mfcs_mali_nir_to_valhall_compiler(self) -> None:
        mali_out = ROOT / "build/graphics/out-mali"
        pan_lib = mali_out / "lib/libmalum_panfrost.a"
        if not pan_lib.is_file() or not (mali_out / "panfrost.flags").is_file():
            self.skipTest("libmalum_panfrost.a not built")
        cpp_src = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include "mfcs_mali_hooks.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "util/ralloc.h"
extern "C" {
#include "panfrost/compiler/pan_compiler.h"
void mfws_log(const char *fmt, ...) { (void)fmt; }
void mfws_flush(void) {}
int mfcs_init_backend(const struct mf_backend_ops *ops, void *backend) {
    (void)ops; (void)backend; return 1;
}
}
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL line %d\n", __LINE__); return __LINE__; } } while (0)

int main() {
    glsl_type_singleton_init_or_ref();
    const nir_shader_compiler_options *opts =
        pan_get_nir_shader_compiler_options(10u, MESA_SHADER_COMPUTE, false);

    // 1. UBO + SSBO + atomic + workgroup_id + num_workgroups
    {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "test_ubo_ssbo_atomic");
        b.shader->info.workgroup_size[0] = 16;
        b.shader->info.workgroup_size[1] = 1;
        b.shader->info.workgroup_size[2] = 1;
        nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
        nir_def *nwg = nir_channel(&b, nir_load_num_workgroups(&b), 0);
        nir_def *scale = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0), .align_mul = 4);
        nir_def *off = nir_ishl_imm(&b, gid, 2);
        nir_def *x = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 0), off, .align_mul = 4);
        nir_def *y = nir_iadd(&b, nir_imul(&b, x, scale), nwg);
        nir_store_ssbo(&b, y, nir_imm_int(&b, 1), off, .write_mask = 1, .align_mul = 4);
        (void)nir_ssbo_atomic(&b, 32, nir_imm_int(&b, 2), nir_imm_int(&b, 0), nir_imm_int(&b, 1),
                              .atomic_op = nir_atomic_op_iadd);
        uint32_t qw = 0, tls = 0, wls = 0, fau = 0;
        uint16_t preload = 0, regs = 0;
        uint8_t alloc = 0;
        uint64_t *code = nullptr;
        CHECK(mf_mali_lower_and_compile_nir(b.shader, &qw, &preload, &regs, &tls, &wls, &fau, &alloc, &code, stderr));
        CHECK(qw >= 16u && code != nullptr && fau >= 4u && regs > 0u && regs <= 64u);
        free(code);
        ralloc_free(b.shader);
    }

    // 2. Shared memory (WLS) + workgroup barrier
    {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "test_wls_barrier");
        b.shader->info.workgroup_size[0] = 32;
        b.shader->info.workgroup_size[1] = 1;
        b.shader->info.workgroup_size[2] = 1;
        b.shader->info.shared_size = 256;
        b.shader->info.shared_memory_explicit_layout = true;
        nir_def *lid = nir_channel(&b, nir_load_local_invocation_id(&b), 0);
        nir_def *soff = nir_ishl_imm(&b, lid, 2);
        nir_def *v = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 0), soff, .align_mul = 4);
        nir_store_shared(&b, v, soff, .write_mask = 1, .align_mul = 4);
        nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
                    .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
        nir_def *rev = nir_ishl_imm(&b, nir_isub_imm(&b, 31, lid), 2);
        nir_def *r = nir_load_shared(&b, 1, 32, rev, .align_mul = 4);
        nir_store_ssbo(&b, r, nir_imm_int(&b, 1), soff, .write_mask = 1, .align_mul = 4);
        uint32_t qw = 0, tls = 0, wls = 0, fau = 0;
        uint16_t preload = 0, regs = 0;
        uint8_t alloc = 0;
        uint64_t *code = nullptr;
        CHECK(mf_mali_lower_and_compile_nir(b.shader, &qw, &preload, &regs, &tls, &wls, &fau, &alloc, &code, stderr));
        CHECK(qw >= 16u && code != nullptr && wls >= 256u);
        free(code);
        ralloc_free(b.shader);
    }

    glsl_type_singleton_decref();
    return 0;
}
"""
        sys_flags: list[str] = []
        for tok in (mali_out / "panfrost.flags").read_text().split():
            if tok.startswith("-I"):
                sys_flags.extend(["-isystem", tok[2:]])
            else:
                sys_flags.append(tok)
        libs = (mali_out / "panfrost.libs").read_text().split()
        mesa_defs = [
            "-D__STDC_CONSTANT_MACROS", "-D__STDC_FORMAT_MACROS", "-D__STDC_LIMIT_MACROS",
            "-DMESA_DEBUG=0", "-DNDEBUG", "-DHAVE_GFX_COMPUTE", "-D_GNU_SOURCE",
            "-DHAVE___BUILTIN_CLZ", "-DHAVE___BUILTIN_CLZLL", "-DHAVE___BUILTIN_CTZ",
            "-DHAVE___BUILTIN_FFS", "-DHAVE___BUILTIN_FFSLL", "-DHAVE___BUILTIN_POPCOUNT",
            "-DHAVE___BUILTIN_POPCOUNTLL", "-DHAVE___BUILTIN_EXPECT", "-DHAVE___BUILTIN_UNREACHABLE",
            "-DHAVE_FUNC_ATTRIBUTE_PACKED", "-DHAVE_FUNC_ATTRIBUTE_UNUSED",
            "-DUSE_GCC_ATOMIC_BUILTINS", "-DHAVE_STRUCT_TIMESPEC", "-DHAVE_TIMESPEC_GET", "-DHAVE_PTHREAD",
        ]
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_mfcs_mali.cpp"
            exe = Path(td) / "test_mfcs_mali"
            src.write_text(cpp_src)
            subprocess.run(
                [
                    "clang++", "-std=c++20", "-O2", "-fno-rtti", "-fno-exceptions",
                    "-Wno-c99-designator", "-Wno-missing-field-initializers",
                    "-Wno-missing-designated-field-initializers", "-Wno-unused-parameter",
                    *mesa_defs,
                    f"-I{ROOT / 'malum-metal/mali'}", f"-I{ROOT / 'malum-metal/v3d'}",
                    f"-I{ROOT / 'malum-air2v3d/runtime'}",
                    *sys_flags,
                    str(src), str(ROOT / "malum-metal/mali/mfcs_mali.cpp"),
                    str(pan_lib), *libs,
                    "-framework", "IOKit", "-framework", "CoreFoundation",
                    "-o", str(exe),
                ],
                env=_clean_env(),
                check=True,
            )
            subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_mfrp_disabled_on_mali_compute_backend(self) -> None:
        # Regression: enabling mfcs_init() on Mali-G610 must NOT activate V3D's
        # mfrp 3D render pipeline (whose NULL V3D devinfo crashed WindowServer
        # in v3d_choose_tile_size and rp_compile_worker -> air_path).
        metal_src = "".join(
            p.read_text(encoding="utf-8") for p in sorted((ROOT / "malum-metal/plugin").glob("*.inc"))
        )
        self.assertIn("#define mfrp_backend_available(conn) (0)", metal_src)
        self.assertEqual(metal_src.count("mfrp_backend_available(gDev.conn)"), 4)
        mfcs_src = "".join(
            p.read_text(encoding="utf-8") for p in sorted((ROOT / "malum-air2v3d/runtime/mfcs").glob("*.inc"))
        )
        self.assertIn("V3D 3D render pipeline unavailable on Mali-G610 compute backend", mfcs_src)
        self.assertIn("V3D 3D render pass unavailable on Mali-G610 compute backend", mfcs_src)


if __name__ == "__main__":
    unittest.main()
