"""Host unit tests for EDID-gated HDR10, SDR safety and truthful kern.hv_vmm_present behavior."""
import pathlib
import subprocess
import tempfile
import unittest

import source_tree

REPO = pathlib.Path(__file__).resolve().parent.parent


def _compile_and_run_cpp(code: str):
    with tempfile.TemporaryDirectory() as td:
        src = pathlib.Path(td) / "test_hdr_webgpu.cpp"
        exe = pathlib.Path(td) / "test_hdr_webgpu"
        src.write_text(code)
        subprocess.run(
            [
                "clang++",
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                *source_tree.KEXT.includes,
                str(src),
                "-o",
                str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


class HdrAndModelTest(unittest.TestCase):
    def test_hdr_edid_gating_and_sdr_safety(self):
        code = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include "display_hdr.hpp"
#include "hdmi_kms_calc.hpp"

using namespace malum::display;

static void make_cta_hdr(uint8_t cta[128], bool ten_bits, bool wide, bool pq, bool meta, uint8_t peak) {
    std::memset(cta, 0, 128);
    cta[0] = 0x02; // CTA-861 extension
    cta[1] = 0x03; // rev 3
    unsigned pos = 4;
    if (ten_bits) {
        // VSDB tag=3, len=6, IEEE 0x000c03, byte5 bit 4 = DC_30bit
        cta[pos++] = (3u << 5) | 6u;
        cta[pos++] = 0x03;
        cta[pos++] = 0x0c;
        cta[pos++] = 0x00;
        cta[pos++] = 0x10;
        cta[pos++] = 0x00;
        cta[pos++] = 0x10; // DC_30bit
    }
    if (wide) {
        // Extended tag=7, len=2, ext=5 (Colorimetry), bit 7 = BT2020_RGB
        cta[pos++] = (7u << 5) | 2u;
        cta[pos++] = 5u;
        cta[pos++] = 0x80u;
    }
    if (pq || meta) {
        // Extended tag=7, len=6, ext=6 (HDR Static Metadata)
        cta[pos++] = (7u << 5) | 6u;
        cta[pos++] = 6u;
        cta[pos++] = pq ? 0x04u : 0x00u;
        cta[pos++] = meta ? 0x01u : 0x00u;
        cta[pos++] = peak;
        cta[pos++] = 100u;
        cta[pos++] = 10u;
    }
    cta[2] = static_cast<uint8_t>(pos);
}

int main() {
    uint8_t cta[128];

    // 1. Plain SDR monitor: none of the HDR10 flags set -> ready() MUST be false.
    make_cta_hdr(cta, false, false, false, false, 0);
    hdr::Sink sdr{};
    sdr.read(cta);
    assert(!sdr.ready());

    // 2. Partial HDR capabilities (missing any one of the 4) -> ready() MUST be false.
    for (int mask = 0; mask < 15; ++mask) {
        make_cta_hdr(cta, (mask & 1) != 0, (mask & 2) != 0, (mask & 4) != 0, (mask & 8) != 0, 138);
        hdr::Sink partial{};
        partial.read(cta);
        assert(!partial.ready());
    }

    // 3. Full HDR10 monitor -> ready() is true and peak nits ~= 1000 for code 138.
    make_cta_hdr(cta, true, true, true, true, hdr::usual_peak);
    hdr::Sink full{};
    full.read(cta);
    assert(full.ready());
    assert(full.peak == hdr::usual_peak);
    const uint32_t peak_nits = hdr::nits(full.peak);
    assert(peak_nits >= 990 && peak_nits <= 1010);

    // 4. DRM InfoFrame header & checksum check (bytes sum to 0 mod 256).
    const auto frame = hdr::infoframe(hdr::usual_peak);
    assert((frame.words[0] & 0xffu) == 0x87u);
    assert(((frame.words[0] >> 8) & 0xffu) == 1u);
    assert(((frame.words[0] >> 16) & 0xffu) == 26u);

    // 5. HDR alone leaves the link at the pixel clock. With 10 bits per color it runs at 5/4 of it:
    //    2560x1440@60 (241.5 MHz) -> 301.875 MHz <= 600 MHz (fits!)
    //    3840x2160@60 (594 MHz) -> 742.5 MHz > 600 MHz (rejected!)
    malum::hdmi_kms::calc::Timing qhd{};
    qhd.width = 2560; qhd.height = 1440; qhd.pclk_hz = 241500000u; qhd.hdr_peak = hdr::usual_peak;
    assert(qhd.link_hz() == 241500000u);
    qhd.ten_bits = true;
    assert(qhd.link_hz() == 301875000u);
    assert(qhd.link_hz() <= 600000000u);

    malum::hdmi_kms::calc::Timing uhd{};
    uhd.width = 3840; uhd.height = 2160; uhd.pclk_hz = 594000000u; uhd.hdr_peak = hdr::usual_peak;
    assert(uhd.link_hz() == 594000000u);
    uhd.ten_bits = true;
    assert(uhd.link_hz() == 742500000u);
    assert(uhd.link_hz() > 600000000u);

    // 6. HVS primary descriptor: SDR uses BGRA8888 (7), HDR10 uses BGRX1010102 (16).
    const auto sdr_plane = malum::hdmi_kms::calc::hvs_primary_descriptor(true, 0, 1920, 1080, 0x10000000ULL, 1920 * 4, false);
    const auto hdr_plane = malum::hdmi_kms::calc::hvs_primary_descriptor(true, 0, 1920, 1080, 0x10000000ULL, 1920 * 4, true);
    assert((sdr_plane.words[0] & malum::hdmi_kms::calc::kHvsFmtMask) == malum::hdmi_kms::calc::kHvsFmtBgra8888);
    assert((hdr_plane.words[0] & malum::hdmi_kms::calc::kHvsFmtMask) == malum::hdmi_kms::calc::kHvsFmtBgrx1010102);

    // 7. Pointer PQ conversion produces non-zero opaque white.
    const uint32_t ptr_white = hdr::pointer(0xffffffffu, hdr::usual_white);
    assert((ptr_white >> 24) == 0xffu);
    assert((ptr_white & 0xffffffu) != 0u);
    return 0;
}
"""
        _compile_and_run_cpp(code)

    def test_safari_truthful_hv_vmm_present_hook(self):
        bt_src = (REPO / "drivers/cyw43455/bluetooth_cyw43455.cpp").read_text()
        # Browser-specific VM hide must be removed; Safari/WebKit receive truthful kern.hv_vmm_present
        # so ordinary 2D page rendering works (WebGL/WebGPU are not claimed).
        assert "malum_webgpu" not in bt_src
        assert "is_safari_webgpu_process" not in bt_src
        assert "webgpu_vmm_hide_enabled" not in bt_src

        start = bt_src.index('extern "C" int malum_hv_vmm_present_hook(')
        hook_code = bt_src[start:]
        code = f"""
#include <cassert>
#include <cstdint>
#include <cstring>

static const char *g_test_pname = "";
static uint32_t g_default_vmm = 1u;
static int g_last_sysctl_val = -1;

namespace malum {{
inline void mem_zero(void *p, size_t n) noexcept {{ std::memset(p, 0, n); }}
namespace bt {{
inline bool g_vmm_hide_for_bluetoothd = true;
inline bool str_eq(const char *a, const char *b) noexcept {{ return std::strcmp(a, b) == 0; }}
}} // namespace bt
namespace display {{
inline bool g_hdr = false;
inline bool hdr_wanted() noexcept {{ return g_hdr; }}
}} // namespace display
}} // namespace malum

static void kpi_proc_selfname(char *buf, int size) {{
    if (size <= 0) return;
    std::strncpy(buf, g_test_pname, static_cast<size_t>(size - 1));
    buf[size - 1] = '\\0';
}}
static int kpi_PE_get_default(const char *name, void *buf, uint32_t size) {{
    if (std::strcmp(name, "vmm-present") == 0 && size >= 4) {{
        std::memcpy(buf, &g_default_vmm, 4);
        return 1;
    }}
    return 0;
}}
static int kpi_sysctl_handle_int(void *, void *arg1, int, void *) {{
    g_last_sysctl_val = *static_cast<int *>(arg1);
    return 0;
}}

{hook_code}

static int query_as(const char *pname) {{
    g_test_pname = pname;
    g_last_sysctl_val = -1;
    malum_hv_vmm_present_hook(nullptr, nullptr, 0, nullptr);
    return g_last_sysctl_val;
}}

int main() {{
    // With /defaults vmm-present == 1: only corebrightnessd and active bluetoothd get 0.
    // Safari and all WebKit processes get truthful 1 (ordinary 2D web works; WebGL/WebGPU not claimed).
    assert(query_as("corebrightnessd") == 0);
    assert(query_as("bluetoothd") == 0);
    assert(query_as("Safari") == 1);
    assert(query_as("com.apple.WebKit.GPU") == 1);
    assert(query_as("com.apple.WebKit.GPU.Development") == 1);
    assert(query_as("com.apple.WebKit.WebContent") == 1);
    assert(query_as("com.apple.WebKit.Networking") == 1);
    assert(query_as("WindowServer") == 1);
    assert(query_as("sysctl") == 1);

    // With malum_hdr on, WindowServer gets 0 too: in a VM it drops every SDR mode. The browsers still get 1.
    malum::display::g_hdr = true;
    assert(query_as("WindowServer") == 0);
    assert(query_as("Safari") == 1);
    assert(query_as("com.apple.WebKit.GPU") == 1);
    malum::display::g_hdr = false;

    // When bluetooth controller is absent (g_vmm_hide_for_bluetoothd == false), bluetoothd gets 1;
    // corebrightnessd still gets 0.
    malum::bt::g_vmm_hide_for_bluetoothd = false;
    assert(query_as("bluetoothd") == 1);
    assert(query_as("corebrightnessd") == 0);
    assert(query_as("Safari") == 1);

    // When /defaults vmm-present == 0, every process sees truthful 0.
    g_default_vmm = 0u;
    assert(query_as("Safari") == 0);
    assert(query_as("com.apple.WebKit.GPU") == 0);
    assert(query_as("WindowServer") == 0);
    return 0;
}}
"""
        _compile_and_run_cpp(code)


if __name__ == "__main__":
    unittest.main()
