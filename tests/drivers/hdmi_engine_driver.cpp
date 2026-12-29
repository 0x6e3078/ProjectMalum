// SPDX-License-Identifier: MIT
// The whole HDMI engine (hdmi_kms_bcm2712.cpp, as hdmi_engine.inc) against a register file in memory: what is in the
// registers after a mode set, and how fast frames then leave the board.
//
//   hdmi_engine WIDTHxHEIGHT PIXEL_HZ HDR_PEAK TEN_BITS [...]     one mode set after the other on HDMI0
//
// Prints one line of name=value for each, then what the engine logged.
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "display_frame_info.hpp"
#include "hdmi_audio_calc.hpp"
#include "vc_mailbox.hpp"

namespace {
std::map<uint64_t, uint32_t> g_registers;
std::string g_log;

constexpr uint64_t kCore = 0x107C701400ULL, kPhy = 0x107C701D00ULL, kRateManager = 0x107C702000ULL,
                   kHvs = 0x107C580000ULL;
} // namespace

namespace malum {
struct MmioRegion {
    uint64_t base = 0ULL;
    bool map(uint64_t phys, size_t) noexcept {
        base = phys;
        return true;
    }
    bool valid() const noexcept { return base != 0ULL; }
    uint32_t rd32(uint32_t off) const noexcept {
        const uint64_t at = base + off;
        if (at == kCore + 0x0CCu)
            return g_registers[kCore + 0x0C4u] & 0xFFFFu; // enabled packet slots are sent
        const uint32_t v = g_registers[at];
        if (at == kCore + 0x0E8u) return (v & ~2u) | ((v & 1u) << 1); // HDMI mode is active once selected
        return v;
    }
    void wr32(uint32_t off, uint32_t v) const noexcept { g_registers[base + off] = v; }
    void wr32_relaxed(uint32_t off, uint32_t v) const noexcept { wr32(off, v); }
};
struct IOLock {};

[[gnu::format(printf, 1, 2)]] void klog(const char *format, ...) noexcept {
    char line[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    g_log += line;
}
void mem_zero(void *p, size_t n) noexcept {
    std::memset(p, 0, n);
}
void udelay(uint32_t) noexcept {}

namespace mbox {
bool set_clock_state(uint32_t, uint32_t) noexcept {
    return true;
}
bool set_clock_rate(uint32_t, uint32_t, uint32_t, uint32_t *) noexcept {
    return true;
}
bool get_max_clock_rate(uint32_t, uint32_t *) noexcept {
    return false;
}
bool scdc_write(uint32_t, uint8_t, uint8_t) noexcept {
    return true;
}
} // namespace mbox
} // namespace malum

using malum::IOLock;
IOLock *kpi_IOLockAlloc() noexcept {
    static IOLock lock;
    return &lock;
}
void kpi_IOLockLock(IOLock *) noexcept {}
void kpi_IOLockUnlock(IOLock *) noexcept {}
void kpi_IOSleep(unsigned) noexcept {}
bool kpi_PE_parse_boot_argn(const char *, void *, int) noexcept {
    return false;
}

#include "hdmi_engine.inc"

namespace {
// Thousandths of a frame per second on the cable. The PHY's registers give the characters per second, as for the
// audio clock. A pixel takes one character at 8 bits per color and 5/4 at 10, and what decides that is the depth in
// the HDMI core: with 0 there and the link at 5/4 a monitor got 74.9 frames per second at 60 Hz (issue #69).
uint64_t frames_mhz(const malum::mbox::EdidTiming &t) {
    const uint64_t characters = malum::hdmi_audio::calc::recover_tmds_hz(
        {g_registers[kPhy + 0x01C], g_registers[kPhy + 0x028], g_registers[kPhy + 0x02C],
         g_registers[kRateManager + 0x018]});
    const uint32_t depth = g_registers[kCore + 0x18C] & 0xFu;
    const uint64_t pixels = depth == 5u ? characters * 4u / 5u : characters;
    const uint64_t total = uint64_t{t.width + uint32_t{t.h_blank}} * (t.height + uint32_t{t.v_blank});
    return (pixels * 1000u + total / 2u) / total;
}

// The driver's frame clock runs with the mode's refresh rate. How far is it off, in microseconds, after a second?
uint64_t clock_error_us(uint32_t refresh_mhz, uint64_t sent_mhz) {
    const uint64_t real = 1000000000000ULL / sent_mhz, begin = 1000000000ULL;
    malum::display::frameinfo::FrameClock clock{};
    clock.restart(1000000000000ULL / refresh_mhz);
    uint64_t worst = 0ULL;
    for (uint64_t t = begin; t < begin + 5000000000ULL; t += 1700000ULL) {
        const uint64_t frame = (t - begin) / real, start = begin + frame * real,
                       said = (clock.sample(t - 100u, t + 100u, static_cast<uint32_t>(frame) & 63u),
                               clock.start(clock.frame));
        const uint64_t off = said > start ? said - start : start - said;
        if (t > begin + 1000000000ULL && off > worst) worst = off;
    }
    return worst / 1000u;
}
} // namespace

int main(int argc, char **argv) {
    using namespace malum;
    g_registers[kHvs + hdmi_kms::calc::kHvsVersionOffset] = 0x53u;
    for (int i = 1; i + 3 < argc; i += 4) {
        mbox::EdidTiming t{};
        unsigned width = 0u, height = 0u;
        if (std::sscanf(argv[i], "%ux%u", &width, &height) != 2) return 2;
        t.width = static_cast<uint16_t>(width);
        t.height = static_cast<uint16_t>(height);
        t.pclk_hz = static_cast<uint32_t>(std::strtoul(argv[i + 1], nullptr, 10));
        t.hdr_peak = static_cast<uint8_t>(std::atoi(argv[i + 2]));
        t.ten_bits = std::atoi(argv[i + 3]) != 0;
        // CTA-861's blanking for 1080p60 and 2160p60
        const bool uhd = height == 2160u;
        t.h_blank = uhd ? 560u : 280u;
        t.h_fp = uhd ? 176u : 88u;
        t.h_sw = uhd ? 88u : 44u;
        t.v_blank = uhd ? 90u : 45u;
        t.v_fp = uhd ? 8u : 4u;
        t.v_sw = uhd ? 10u : 5u;
        t.refresh_mhz = 60000u;
        hdmi_kms::ModeSetResult out{};
        const bool ok = hdmi_kms::set_mode(0u, t, 0x10000000ULL, t.width * 4u, 0x600u, true, true, out);
        if (!ok) {
            std::printf("ok=0\n");
            continue;
        }
        const uint64_t sent = frames_mhz(t);
        std::printf("ok=1 frames_mhz=%llu clock_error_us=%llu deep_color=%u gcp_config=%u gcp_word=%u "
                    "packets=%u pixels=%u scrambled=%u\n",
                    static_cast<unsigned long long>(sent),
                    static_cast<unsigned long long>(clock_error_us(t.refresh_mhz, sent)),
                    g_registers[kCore + 0x18C], g_registers[kCore + 0x194], g_registers[kCore + 0x198],
                    g_registers[kCore + 0x0C4], out.hvs_primary[0] & hdmi_kms::calc::kHvsFmtMask,
                    g_registers[kCore + 0x1E4] & 1u);
    }
    std::fputs(g_log.c_str(), stdout);
}
