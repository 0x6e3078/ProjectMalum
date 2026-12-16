/* Clean-room BCM2712 VideoCore Property Mailbox implementation. */

#include "vc_mailbox.hpp"
#include "nvme_bcm2712.hpp"
#include "board_info.hpp"
#include "status_bcm2712.hpp"
#include "vma2_kpi.hpp"
#include "eth_rp1_macb.hpp"
#include "fan_control.hpp"
#include "pmic_rails.hpp"

namespace ravyn::mbox {

namespace {

/* Verified BCM2712 physical addresses (bcm2712-rpi-5-b.dtb).
 * Low-RAM DMA arena at 0x06000000 is clear of EEPROM image (<0x05000000),
 * optional initramfs (0x08000000), and XNU RAM (0x40000000+). */
inline constexpr uint64_t kVcMboxPhys = 0x107c013880ULL;
inline constexpr uint64_t kMboxDmaPhys = 0x06000000ULL;

inline constexpr uint32_t kMboxRegRead = 0x00u;
inline constexpr uint32_t kMboxRegStatus = 0x18u;
inline constexpr uint32_t kMboxRegWrite = 0x20u;
inline constexpr uint32_t kMboxFull = 0x80000000u;
inline constexpr uint32_t kMboxEmpty = 0x40000000u;
inline constexpr uint32_t kPropChannel = 8u;

inline constexpr uint32_t kTagGetFirmwareRev = 0x00000001u;
inline constexpr uint32_t kTagGetBoardRev = 0x00010002u;
inline constexpr uint32_t kTagGetBoardMac = 0x00010003u;
inline constexpr uint32_t kTagGetBoardSerial = 0x00010004u;
inline constexpr uint32_t kTagGetClockRate = 0x00030002u;
inline constexpr uint32_t kTagGetMaxClockRate = 0x00030004u;
inline constexpr uint32_t kTagGetTemperature = 0x00030006u;
inline constexpr uint32_t kTagGetMinClockRate = 0x00030007u;
inline constexpr uint32_t kTagGetMaxTemp = 0x0003000au;
inline constexpr uint32_t kTagGetThrottled = 0x00030046u;
inline constexpr uint32_t kTagGetClockMeasured = 0x00030047u;
inline constexpr uint32_t kTagGetGencmdResult = 0x00030080u;
inline constexpr uint32_t kGencmdMaxString = 1024u;
inline constexpr uint32_t kTagGetRtcReg = 0x00030087u;
inline constexpr uint32_t kTagSetRtcReg = 0x00038087u;
inline constexpr uint32_t kTagSetClockState = 0x00038001u;
inline constexpr uint32_t kTagSetClockRate = 0x00038002u;

struct State {
    bool ready;
    IOLock *lock;
    MmioRegion reg;
    MmioRegion dma;
    uint32_t board_rev;
    uint32_t arm_min_hz;
    uint32_t arm_max_hz;
    uint32_t arm_target_hz;
    uint32_t v3d_min_hz;
    uint32_t v3d_max_hz;
    uint32_t v3d_target_hz;
    uint32_t core_max_hz;
    bool thermal_throttled;
    board::Throttle throttle; /* boot, then owned by the watchdog */
    uint32_t last_temp_millic;
    uint32_t pmic_period_s;
    uint64_t pmic_uv;
    uint64_t pmic_ua;
    bool pmic_ok;
};

State g{};
bool g_timeout_logged = false;

/* Raspberry Pi firmware wiki, Mailbox property interface: the response overwrites
 * the request, echoing buffer size, success code, tag and value-buffer size. A late
 * reply to an earlier timed-out call is rejected by the header/tag checks below. */
bool call_property(uint32_t *words, uint32_t count) noexcept {
    if (!g.ready || count < 4u || count > 272u) return false;
    const uint32_t total_bytes = count * 4u;
    const uint32_t req_tag = words[2];
    kpi_IOLockLock(g.lock);

    auto *dst = reinterpret_cast<volatile uint32_t *>(g.dma.raw());
    for (uint32_t i = 0; i < count; ++i)
        dst[i] = words[i];
    __asm__ volatile("dsb sy" ::: "memory");

    bool ok = false;
    for (uint32_t i = 0; i < 100000u; ++i) {
        if ((g.reg.rd32(kMboxRegStatus) & kMboxFull) == 0u) {
            ok = true;
            break;
        }
    }
    if (!ok) {
        if (!g_timeout_logged) {
            g_timeout_logged = true;
            klog("[RAVYN-MBOX] timeout waiting for mailbox full clear (tag=0x%08x)\n", req_tag);
        }
        kpi_IOLockUnlock(g.lock);
        return false;
    }

    const uint32_t msg = (static_cast<uint32_t>(kMboxDmaPhys) & ~0xfu) | kPropChannel;
    g.reg.wr32(kMboxRegWrite, msg);

    ok = false;
    for (uint32_t i = 0; i < 500000u; ++i) {
        if ((g.reg.rd32(kMboxRegStatus) & kMboxEmpty) != 0u) continue;
        const uint32_t resp = g.reg.rd32(kMboxRegRead);
        if ((resp & 0xfu) == kPropChannel) {
            ok = true;
            break;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");

    if (ok) {
        for (uint32_t i = 0; i < count; ++i)
            words[i] = dst[i];
        ok = (words[0] == total_bytes) && (words[1] == 0x80000000u) && (words[2] == req_tag);
    } else if (!g_timeout_logged) {
        g_timeout_logged = true;
        klog("[RAVYN-MBOX] timeout waiting for property reply (tag=0x%08x)\n", req_tag);
    }
    kpi_IOLockUnlock(g.lock);
    return ok;
}

bool query_u32(uint32_t tag, uint32_t id, uint32_t *out) noexcept {
    uint32_t req[8] = {32u, 0u, tag, 8u, 4u, id, 0u, 0u};
    if (!call_property(req, 8u) || !board::tag_reply(req[4], 8u, tag, req[2], 8u, req[3]) ||
        !board::id_reply(req[4], id, req[5], tag == kTagGetClockMeasured))
        return false;
    if (out) *out = req[6];
    return true;
}

bool query_no_id(uint32_t tag, uint32_t *out) noexcept {
    uint32_t req[7] = {28u, 0u, tag, 4u, 0u, 0u, 0u};
    if (!call_property(req, 7u) || !board::tag_reply(req[4], 4u, tag, req[2], 4u, req[3])) return false;
    if (out) *out = req[5];
    return true;
}

/* MHz request -> Hz clamped to the firmware's [min, max]. Done in 64 bits: a 32-bit
 * mhz * 1000000 wraps above 4294 MHz and could turn a huge request into a tiny clock. */
uint32_t clamp_mhz_to_hz(uint32_t mhz, uint32_t min_hz, uint32_t max_hz) noexcept {
    uint64_t hz = static_cast<uint64_t>(mhz) * 1000000ull;
    if (max_hz && hz > max_hz) hz = max_hz;
    if (min_hz && hz < min_hz) hz = min_hz;
    return hz > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(hz);
}

uint32_t boot_target_hz(const char *name, uint32_t req_mhz, uint32_t min_hz, uint32_t max_hz) noexcept {
    if (!req_mhz) return max_hz;
    const uint32_t hz = clamp_mhz_to_hz(req_mhz, min_hz, max_hz);
    if (static_cast<uint64_t>(req_mhz) * 1000000ull != hz)
        klog("[RAVYN-MBOX] %s=%u MHz clamped to %u MHz (range %u..%u MHz)\n", name, req_mhz, hz / 1000000u,
             min_hz / 1000000u, max_hz / 1000000u);
    return hz;
}

constexpr uint32_t kThermalSafeArmHz = 2400000000u;
constexpr uint32_t kThermalSafeV3dHz = 800000000u;

/* Applies the stored ARM/V3D targets. On failure the stored target becomes the clock
 * firmware reports, so the fan overclock policy never trusts a target that did not apply. */
bool apply_target_clocks(bool log_result) noexcept {
    /* Only adjust ARM and V3D clocks; never push BCM2712 CORE fabric clock. */
    const uint32_t arm = arm_target_hz(), v3d = v3d_target_hz();
    uint32_t arm_actual = 0;
    bool arm_ok = true, v3d_ok = true;
    if (arm != 0u) {
        arm_ok = set_clock_rate(kClkArm, arm, 0u, &arm_actual);
        if (!arm_ok) {
            uint32_t cur = 0;
            const bool read = get_clock_rate(kClkArm, &cur);
            __atomic_store_n(&g.arm_target_hz, read ? cur : 0u, __ATOMIC_RELAXED);
            klog("[RAVYN-MBOX] ARM clock set to %u MHz failed; target now %u MHz%s\n", arm / 1000000u,
                 read ? cur / 1000000u : 0u, read ? "" : " (unread)");
        }
    }
    if (v3d != 0u) {
        v3d_ok = set_clock_rate(kClkV3d, v3d, 0u, nullptr);
        if (!v3d_ok) {
            uint32_t cur = 0;
            const bool read = get_clock_rate(kClkV3d, &cur);
            __atomic_store_n(&g.v3d_target_hz, read ? cur : 0u, __ATOMIC_RELAXED);
            klog("[RAVYN-MBOX] V3D clock set to %u MHz failed; target now %u MHz%s\n", v3d / 1000000u,
                 read ? cur / 1000000u : 0u, read ? "" : " (unread)");
        }
    }
    udelay(2000u);
    if (log_result && arm_ok && arm != 0u) {
        uint32_t meas = 0;
        get_clock_measured(kClkArm, &meas);
        klog("[RAVYN-MBOX] ARM clock target=%u MHz -> actual=%u MHz (meas=%u MHz)\n", arm / 1000000u,
             arm_actual / 1000000u, meas / 1000000u);
    }
    return arm_ok && v3d_ok;
}

/* Linux drivers/hwmon/raspberrypi-hwmon.c uses one in/out u32, not an
 * {id, value} pair. Leave the clear mask zero to preserve firmware history. */
bool poll_throttle() noexcept {
    uint32_t sample;
    if (!query_no_id(kTagGetThrottled, &sample)) return false;
    const uint32_t changed = g.throttle.update(sample);
    const char *names[] = {"under-voltage", "ARM frequency capped", "throttled", "soft temperature limit"};
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t bit = 1u << i;
        if (changed & bit)
            klog("[RAVYN-PWR] %s now=%u has occurred=%u (flags=0x%x)\n", names[i], (sample & bit) ? 1u : 0u,
                 (g.throttle.sticky & bit) ? 1u : 0u, sample);
    }
    return true;
}

void thermal_watchdog_thread(void *) {
    constexpr uint32_t kHighMilliC = 82000u;
    constexpr uint32_t kLowMilliC = 72000u;
    char *pmic_buf =
        g.pmic_period_s != 0u ? static_cast<char *>(kpi_IOMallocData(kGencmdMaxString)) : nullptr;
    uint32_t pmic_countdown = 1u;
    bool pmic_have_buf = false;
    bool pmic_published = false;
    for (;;) {
        kpi_IOSleep(fanctl::kPollMs);
        const bool throttle_ok = poll_throttle();
        const uint32_t now_ms = static_cast<uint32_t>(now_usec() / 1000u);
        nvme::poll_smart(now_ms);
        if (pmic_buf && g.pmic_period_s != 0u) {
            if (--pmic_countdown == 0u) {
                pmic_countdown = g.pmic_period_s;
                uint32_t pmic_status = 0u;
                const bool ok =
                    gencmd("pmic_read_adc", pmic_buf, kGencmdMaxString, &pmic_status) && pmic_status == 0u;
                const char *text = ok ? pmic_buf : nullptr;
                const auto core = pmic::read(text, "VDD_CORE");
                if (core.paired()) {
                    __atomic_store_n(&g.pmic_uv, core.uv, __ATOMIC_RELAXED);
                    __atomic_store_n(&g.pmic_ua, core.ua, __ATOMIC_RELAXED);
                }
                __atomic_store_n(&g.pmic_ok, core.paired(), __ATOMIC_RELEASE);
                pmic_have_buf = ok;
                pmic_published = status::update_pmic(text);
            } else if (pmic_have_buf && !pmic_published) {
                pmic_published = status::update_pmic(pmic_buf);
            }
        }
        uint32_t temp = 0;
        const bool temp_ok = get_temperature(&temp);
        if (temp_ok && temp > 0u && temp < 125000u)
            __atomic_store_n(&g.last_temp_millic, temp, __ATOMIC_RELEASE);
        const uint32_t arm = arm_target_hz(), v3d = v3d_target_hz();
        if (temp_ok && !g.thermal_throttled && temp >= kHighMilliC) {
            __atomic_store_n(&g.thermal_throttled, true, __ATOMIC_RELAXED);
            const uint32_t safe_arm = (arm > kThermalSafeArmHz) ? kThermalSafeArmHz : arm;
            const uint32_t safe_v3d = (v3d > kThermalSafeV3dHz) ? kThermalSafeV3dHz : v3d;
            const bool arm_ok = !safe_arm || set_clock_rate(kClkArm, safe_arm, 0u, nullptr);
            const bool v3d_ok = !safe_v3d || set_clock_rate(kClkV3d, safe_v3d, 0u, nullptr);
            if (arm_ok && v3d_ok)
                klog("[RAVYN-THERMAL] die=%u.%u C >= 82.0 C -> safe clocks (%u/%u MHz)\n", temp / 1000u,
                     (temp % 1000u) / 100u, safe_arm / 1000000u, safe_v3d / 1000000u);
            else
                klog("[RAVYN-THERMAL] die=%u.%u C >= 82.0 C -> safe clock set FAILED (arm=%s v3d=%s)\n",
                     temp / 1000u, (temp % 1000u) / 100u, arm_ok ? "ok" : "failed", v3d_ok ? "ok" : "failed");
        } else if (temp_ok && g.thermal_throttled && temp <= kLowMilliC) {
            __atomic_store_n(&g.thermal_throttled, false, __ATOMIC_RELAXED);
            if (apply_target_clocks(false))
                klog("[RAVYN-THERMAL] die=%u.%u C <= 72.0 C -> restored clocks (%u/%u MHz)\n", temp / 1000u,
                     (temp % 1000u) / 100u, arm / 1000000u, v3d / 1000000u);
            else
                klog("[RAVYN-THERMAL] die=%u.%u C <= 72.0 C -> clock restore FAILED\n", temp / 1000u,
                     (temp % 1000u) / 100u);
        }
        const auto sample = fan::update(temp_ok, temp, now_ms, g.thermal_throttled);
        status::update(temp_ok, temp, throttle_ok, g.throttle, g.thermal_throttled, sample);
    }
}

} // namespace

bool init() noexcept {
    if (g.ready) return true;
    g.lock = kpi_IOLockAlloc();
    if (!g.lock) return false;
    if (!g.reg.map(kVcMboxPhys, 0x1000u) || !g.dma.map(kMboxDmaPhys, 0x1000u)) {
        klog("[RAVYN-MBOX] failed to map VideoCore mailbox MMIO/DMA\n");
        return false;
    }
    g.ready = true;

    uint32_t arm_cur = 0, arm_meas = 0, v3d_cur = 0, core_cur = 0, emmc_cur = 0;
    uint32_t temp = 0, max_temp = 0;
    query_no_id(kTagGetBoardRev, &g.board_rev);
    query_u32(kTagGetClockRate, kClkArm, &arm_cur);
    query_u32(kTagGetClockMeasured, kClkArm, &arm_meas);
    query_u32(kTagGetMinClockRate, kClkArm, &g.arm_min_hz);
    query_u32(kTagGetMaxClockRate, kClkArm, &g.arm_max_hz);
    query_u32(kTagGetClockRate, kClkV3d, &v3d_cur);
    query_u32(kTagGetMinClockRate, kClkV3d, &g.v3d_min_hz);
    query_u32(kTagGetMaxClockRate, kClkV3d, &g.v3d_max_hz);
    query_u32(kTagGetClockRate, kClkCore, &core_cur);
    query_u32(kTagGetMaxClockRate, kClkCore, &g.core_max_hz);
    query_u32(kTagGetClockRate, kClkEmmc2, &emmc_cur);
    query_u32(kTagGetTemperature, 0u, &temp);
    query_u32(kTagGetMaxTemp, 0u, &max_temp);
    const bool throttle_ok = poll_throttle();

    klog("[RAVYN-MBOX] BCM2712 rev=0x%x temp=%u.%u C (max=%u.%u C) throttled=0x%x%s\n", g.board_rev,
         temp / 1000u, (temp % 1000u) / 100u, max_temp / 1000u, (max_temp % 1000u) / 100u, g.throttle.raw,
         throttle_ok ? "" : " (read failed)");
    klog("[RAVYN-MBOX] CLOCKS ARM=%u/%u MHz (meas=%u) V3D=%u/%u MHz CORE=%u/%u MHz EMMC2=%u MHz\n",
         arm_cur / 1000000u, g.arm_max_hz / 1000000u, arm_meas / 1000000u, v3d_cur / 1000000u,
         g.v3d_max_hz / 1000000u, core_cur / 1000000u, g.core_max_hz / 1000000u, emmc_cur / 1000000u);

    uint32_t req_arm_mhz = 0, req_v3d_mhz = 0;
    kpi_PE_parse_boot_argn("pi5_arm_mhz", &req_arm_mhz, sizeof(req_arm_mhz));
    kpi_PE_parse_boot_argn("pi5_v3d_mhz", &req_v3d_mhz, sizeof(req_v3d_mhz));

    g.arm_target_hz = boot_target_hz("pi5_arm_mhz", req_arm_mhz, g.arm_min_hz, g.arm_max_hz);
    g.v3d_target_hz = boot_target_hz("pi5_v3d_mhz", req_v3d_mhz, g.v3d_min_hz, g.v3d_max_hz);

    uint32_t pmic_s = 30u;
    kpi_PE_parse_boot_argn("malum_pmic_s", &pmic_s, sizeof(pmic_s));
    if (pmic_s != 0u && pmic_s < 5u) pmic_s = 5u;
    g.pmic_period_s = pmic_s;

    apply_target_clocks(true);
    klog("[RAVYN-MBOX] Starting thermal watchdog thread...\n");
    kpi_IOCreateThread(thermal_watchdog_thread, nullptr);
    klog("[RAVYN-MBOX] Mailbox ready!\n");
    return true;
}

bool is_ready() noexcept {
    return g.ready;
}
uint32_t board_revision() noexcept {
    return g.board_rev;
}
bool firmware_revision(uint32_t &out) noexcept {
    return query_no_id(kTagGetFirmwareRev, &out);
}

/* RPi firmware wiki Mailbox-property-interface: SET_CLOCK_STATE (0x00038001) takes
 * 8 bytes and replies 8; SET_CLOCK_RATE (0x00038002) takes 12 and replies 8
 * (clock id, actual rate), also matched by Linux clk-raspberrypi.c. */
bool set_clock_state(uint32_t clk_id, uint32_t state) noexcept {
    uint32_t req[8] = {32u, 0u, kTagSetClockState, 8u, 8u, clk_id, state, 0u};
    return call_property(req, 8u) && board::tag_reply(req[4], 8u, kTagSetClockState, req[2], 8u, req[3]);
}

bool set_clock_rate(uint32_t clk_id, uint32_t rate_hz, uint32_t skip_turbo, uint32_t *actual_hz) noexcept {
    uint32_t req[9] = {36u, 0u, kTagSetClockRate, 12u, 12u, clk_id, rate_hz, skip_turbo, 0u};
    if (!call_property(req, 9u) || !board::tag_reply(req[4], 8u, kTagSetClockRate, req[2], 12u, req[3]))
        return false;
    if (actual_hz) *actual_hz = req[6];
    return true;
}

bool get_clock_rate(uint32_t clk_id, uint32_t *out_hz) noexcept {
    return query_u32(kTagGetClockRate, clk_id, out_hz);
}

bool get_clock_measured(uint32_t clk_id, uint32_t *out_hz) noexcept {
    return query_u32(kTagGetClockMeasured, clk_id, out_hz);
}

bool get_temperature(uint32_t *out_millic) noexcept {
    return query_u32(kTagGetTemperature, 0u, out_millic);
}

bool alloc_framebuffer(uint32_t width, uint32_t height, uint32_t depth, FramebufferInfo &out,
                       bool double_buffer) noexcept {
    if (!g.ready) return false;
    const uint32_t req_vh = double_buffer ? (height * 2u) : height;
    uint32_t req[36] = {
        36u * 4u,    0u, 0x00048003u, 8u,    8u,     width, height, /* Set physical WH */
        0x00048004u, 8u, 8u,          width, req_vh, /* Set virtual WH (2x height -> tear-free double buffer) */
        0x00048009u, 8u, 8u,          0u,    0u,     /* Set virtual offset (0,0) */
        0x00048005u, 4u, 4u,          depth,         /* Set depth (32 bpp) */
        0x00048006u, 4u, 4u,          0u,            /* Set pixel order (0 = BGR -> BGRA) */
        0x00040001u, 8u, 4u,          4096u, 0u,     /* Allocate framebuffer (4K aligned) */
        0x00040008u, 4u, 4u,          0u,            /* Get pitch */
        0u,          0u};
    /* RPi firmware wiki Mailbox-property-interface frame buffer tags: every reply echoes
     * tag and buffer size and sets the success bit with the documented payload length. */
    const bool ok = call_property(req, 36u) &&
                    board::tag_reply(req[4], 8u, 0x00048003u, req[2], 8u, req[3]) &&
                    board::tag_reply(req[9], 8u, 0x00048004u, req[7], 8u, req[8]) &&
                    board::tag_reply(req[14], 8u, 0x00048009u, req[12], 8u, req[13]) &&
                    board::tag_reply(req[19], 4u, 0x00048005u, req[17], 4u, req[18]) &&
                    board::tag_reply(req[23], 4u, 0x00048006u, req[21], 4u, req[22]) &&
                    board::tag_reply(req[27], 8u, 0x00040001u, req[25], 8u, req[26]) &&
                    board::tag_reply(req[32], 4u, 0x00040008u, req[30], 4u, req[31]);
    if (!ok) {
        if (double_buffer) {
            return alloc_framebuffer(width, height, depth, out, false);
        }
        return false;
    }
    const uint32_t bus_addr = req[28];
    const uint32_t fb_size = req[29];
    const uint32_t pitch = req[33];
    const uint64_t pa = static_cast<uint64_t>(bus_addr & 0x3FFFFFFFu);
    if (pa == 0ULL || fb_size == 0u || pitch == 0u) {
        if (double_buffer) {
            return alloc_framebuffer(width, height, depth, out, false);
        }
        return false;
    }

    out.phys_addr = pa;
    out.size = fb_size;
    out.width = req[5] ? req[5] : width;
    out.height = req[6] ? req[6] : height;
    out.virtual_height = req[11] ? req[11] : out.height;
    out.pitch = pitch;
    out.depth = req[20] ? req[20] : depth;
    return true;
}

bool set_virtual_offset(uint32_t x, uint32_t y) noexcept {
    if (!g.ready) return false;
    uint32_t req[8] = {32u, 0u, 0x00048009u, 8u, 8u, x, y, 0u};
    /* Wiki tag 0x00048009: 8-byte request and response. */
    return call_property(req, 8u) && board::tag_reply(req[4], 8u, 0x00048009u, req[2], 8u, req[3]);
}

bool wait_vsync() noexcept {
    if (!g.ready) return false;
    /* Linux include/soc/bcm2835/raspberrypi-firmware.h:
     * RPI_FIRMWARE_FRAMEBUFFER_SET_VSYNC (0x0004800e), one u32 value. */
    uint32_t req[7] = {28u, 0u, 0x0004800eu, 4u, 4u, 0u, 0u};
    return call_property(req, 7u) && board::tag_reply(req[4], 0u, 0x0004800eu, req[2], 4u, req[3]);
}

bool blank_screen(bool blank) noexcept {
    if (!g.ready) return false;
    /* Wiki tag 0x00040002 (blank screen): 4-byte request and response. */
    uint32_t req[7] = {28u, 0u, 0x00040002u, 4u, 4u, blank ? 1u : 0u, 0u};
    return call_property(req, 7u) && board::tag_reply(req[4], 4u, 0x00040002u, req[2], 4u, req[3]);
}

uint32_t get_num_displays() noexcept {
    if (!g.ready) return 1u;
    /* Linux raspberrypi-firmware.h: FRAMEBUFFER_GET_NUM_DISPLAYS (0x00040013) and
     * FRAMEBUFFER_SET_DISPLAY_NUM (0x00048013) carry one u32 value. */
    uint32_t req[7] = {28u, 0u, 0x00040013u, 4u, 0u, 0u, 0u};
    if (!call_property(req, 7u) || !board::tag_reply(req[4], 0u, 0x00040013u, req[2], 4u, req[3]) ||
        req[5] == 0u)
        return 1u;
    return req[5];
}

bool set_display_num(uint32_t display_id) noexcept {
    if (!g.ready) return false;
    uint32_t req[7] = {28u, 0u, 0x00048013u, 4u, 4u, display_id, 0u};
    return call_property(req, 7u) && board::tag_reply(req[4], 0u, 0x00048013u, req[2], 4u, req[3]);
}

namespace {
uint32_t g_edid_display_id = 0xffffffffu;

bool edid_sum_ok(const uint8_t *b) noexcept {
    uint8_t sum = 0u;
    for (uint32_t i = 0; i < 128u; ++i)
        sum = static_cast<uint8_t>(sum + b[i]);
    return sum == 0u;
}

bool edid_header_ok(const uint8_t *b) noexcept {
    static constexpr uint8_t kHeader[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (uint32_t i = 0; i < 8u; ++i)
        if (b[i] != kHeader[i]) return false;
    return edid_sum_ok(b);
}

bool edid_block_ok(uint32_t block_num, const uint8_t *b) noexcept {
    return block_num == 0u ? edid_header_ok(b) : (b[0] != 0u && edid_sum_ok(b));
}
} // namespace

uint32_t edid_display_id() noexcept {
    return g_edid_display_id;
}

bool get_edid_block(uint32_t block_num, uint8_t out_block[128]) noexcept {
    if (!g.ready || !out_block) return false;
    uint32_t req[40]{};
    req[0] = sizeof(req);
    req[1] = 0u;
    req[2] = 0x00030020u;
    req[3] = 136u;
    req[4] = 4u;
    req[5] = block_num;
    req[6] = 0u;
    req[39] = 0u;
    /* Wiki tag 0x00030020: 4-byte request, 136-byte reply (block, status, 128 EDID). */
    if (call_property(req, 40u) && board::tag_reply(req[4], 136u, 0x00030020u, req[2], 136u, req[3]) &&
        req[6] == 0u && edid_header_ok(reinterpret_cast<const uint8_t *>(&req[7]))) {
        mem_copy(out_block, &req[7], 128u);
        return true;
    }
    /* Pi 4/5 firmware with more than one HDMI port: the per-display tag (as the Linux firmware-KMS driver uses):
     * {block, display id, edid[128]}. Display ids come from the framebuffer display-id tag; HDMI0/HDMI1 are
     * usually 2/7, so those are tried as well. */
    uint32_t ids[6] = {2u, 7u, 0u, 1u, 0u, 0u};
    uint32_t n_ids = 4u;
    for (uint32_t idx = 0u; idx < 2u; ++idx) {
        /* Linux raspberrypi-firmware.h: FRAMEBUFFER_GET_DISPLAY_ID (0x00040016). */
        uint32_t q[7] = {28u, 0u, 0x00040016u, 4u, 4u, idx, 0u};
        if (call_property(q, 7u) && board::tag_reply(q[4], 0u, 0x00040016u, q[2], 4u, q[3]) && q[5] != idx)
            ids[n_ids++] = q[5];
    }
    for (uint32_t i = 0u; i < n_ids; ++i) {
        uint32_t r[40]{};
        r[0] = sizeof(r);
        r[2] = 0x00030023u;
        r[3] = 136u;
        r[4] = 8u;
        r[5] = block_num;
        r[6] = ids[i];
        /* Linux raspberrypi-firmware.h: GET_EDID_BLOCK_DISPLAY (0x00030023). */
        if (call_property(r, 40u) && board::tag_reply(r[4], 0u, 0x00030023u, r[2], 136u, r[3]) &&
            edid_block_ok(block_num, reinterpret_cast<const uint8_t *>(&r[7]))) {
            mem_copy(out_block, &r[7], 128u);
            g_edid_display_id = ids[i];
            return true;
        }
    }
    return false;
}

bool parse_edid_preferred_mode(const uint8_t edid[128], EdidMode &out) noexcept {
    mem_zero(&out, sizeof(out));
    if (!edid) return false;
    static constexpr uint8_t kHeader[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (uint32_t i = 0; i < 8u; ++i) {
        if (edid[i] != kHeader[i]) return false;
    }
    uint8_t sum = 0u;
    for (uint32_t i = 0; i < 128u; ++i)
        sum = static_cast<uint8_t>(sum + edid[i]);
    if (sum != 0u) return false;

    const uint16_t mfg = static_cast<uint16_t>((static_cast<uint16_t>(edid[8]) << 8) | edid[9]);
    out.manufacturer[0] = static_cast<char>(((mfg >> 10) & 0x1Fu) + '@');
    out.manufacturer[1] = static_cast<char>(((mfg >> 5) & 0x1Fu) + '@');
    out.manufacturer[2] = static_cast<char>((mfg & 0x1Fu) + '@');
    out.manufacturer[3] = 0;
    out.width_cm = edid[21];
    out.height_cm = edid[22];

    for (uint32_t slot = 0; slot < 4u; ++slot) {
        const uint8_t *d = edid + 54u + slot * 18u;
        if (d[0] == 0u && d[1] == 0u && d[2] == 0u && d[3] == 0xFCu) {
            uint32_t n = 0u;
            for (; n < 13u; ++n) {
                const uint8_t ch = d[5u + n];
                if (ch == 0x0Au || ch == 0x00u) break;
                out.monitor_name[n] = static_cast<char>(ch);
            }
            while (n > 0u && out.monitor_name[n - 1u] == ' ')
                --n;
            out.monitor_name[n] = 0;
            break;
        }
    }

    const uint8_t *dtd = edid + 54u;
    const uint32_t pclk_10khz = static_cast<uint32_t>(dtd[0]) | (static_cast<uint32_t>(dtd[1]) << 8);
    if (pclk_10khz == 0u) return false;
    const uint32_t h_active = static_cast<uint32_t>(dtd[2]) | ((static_cast<uint32_t>(dtd[4]) & 0xF0u) << 4);
    const uint32_t h_blank = static_cast<uint32_t>(dtd[3]) | ((static_cast<uint32_t>(dtd[4]) & 0x0Fu) << 8);
    const uint32_t v_active = static_cast<uint32_t>(dtd[5]) | ((static_cast<uint32_t>(dtd[7]) & 0xF0u) << 4);
    const uint32_t v_blank = static_cast<uint32_t>(dtd[6]) | ((static_cast<uint32_t>(dtd[7]) & 0x0Fu) << 8);
    if (h_active == 0u || v_active == 0u) return false;

    const uint64_t total_px =
        static_cast<uint64_t>(h_active + h_blank) * static_cast<uint64_t>(v_active + v_blank);
    out.width = h_active;
    out.height = v_active;
    out.interlaced = (dtd[17] & 0x80u) != 0u;
    out.refresh_mhz =
        (total_px > 0ULL)
            ? static_cast<uint32_t>((static_cast<uint64_t>(pclk_10khz) * 10000000ULL) / total_px)
            : 60000u;
    out.valid = true;
    return true;
}

bool get_rtc_reg(uint32_t reg_id, uint32_t *out_val) noexcept {
    if (!g.ready || !out_val) return false;
    uint32_t req[8] = {32u, 0u, kTagGetRtcReg, 8u, 8u, reg_id, 0u, 0u};
    if (!call_property(req, 8u) || req[2] != kTagGetRtcReg || req[3] != 8u ||
        !board::rtc_reply(req[4], reg_id, req[5]))
        return false;
    *out_val = req[6];
    return true;
}

bool set_rtc_reg(uint32_t reg_id, uint32_t val) noexcept {
    if (!g.ready) return false;
    /* GET_RTC_REG reports four bytes/zero echo on Pi 5 firmware (rtc_reply); accept any
     * success length for SET_RTC_REG, but still require the echoed tag and size. */
    uint32_t req[8] = {32u, 0u, kTagSetRtcReg, 8u, 8u, reg_id, val, 0u};
    return call_property(req, 8u) && board::tag_reply(req[4], 0u, kTagSetRtcReg, req[2], 8u, req[3]);
}

bool get_board_serial(char (&out)[17]) noexcept {
    /* Wiki tag 0x00010004: u64 serial, 8-byte reply in an 8-byte buffer. */
    uint32_t req[8] = {32u, 0u, kTagGetBoardSerial, 8u, 0u, 0u, 0u, 0u};
    return call_property(req, 8u) && board::tag_reply(req[4], 8u, kTagGetBoardSerial, req[2], 8u, req[3]) &&
           board::format_serial(req[5], req[6], out);
}

/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
bool gencmd(const char *cmd, char *out, uint32_t out_len, uint32_t *out_status) noexcept {
    if (out && out_len) out[0] = '\0';
    if (!g.ready || !cmd || !out || out_len < 2u) return false;
    uint32_t len = 0;
    while (cmd[len])
        ++len;
    if (len + 1u >= kGencmdMaxString) return false;

    /* Layout used by vcgencmd: {size, code, tag, buf_len, req_len, status, string[1024], end}. */
    constexpr uint32_t kWords = 6u + kGencmdMaxString / 4u + 1u;
    static_assert(kWords * 4u <= 0x1000u, "gencmd request must fit the 4 KiB DMA arena");
    uint32_t req[kWords];
    mem_zero(req, sizeof(req));
    req[0] = kWords * 4u;
    req[2] = kTagGetGencmdResult;
    req[3] = kGencmdMaxString;
    auto *str = reinterpret_cast<char *>(&req[6]);
    for (uint32_t i = 0; i < len; ++i)
        str[i] = cmd[i];
    if (!call_property(req, kWords)) return false;
    if ((req[4] & 0x80000000u) == 0u) return false;
    if (out_status) *out_status = req[5];
    uint32_t i = 0;
    for (; i + 1u < out_len && i < kGencmdMaxString && str[i]; ++i)
        out[i] = str[i];
    out[i] = '\0';
    return true;
}

bool get_board_mac(uint8_t out_mac[6]) noexcept {
    if (!g.ready || !out_mac) return false;
    /* Wiki tag 0x00010003: 6-byte MAC in an 8-byte value buffer. */
    uint32_t req[8] = {32u, 0u, kTagGetBoardMac, 8u, 0u, 0u, 0u, 0u};
    if (!call_property(req, 8u) || !board::tag_reply(req[4], 6u, kTagGetBoardMac, req[2], 8u, req[3]))
        return false;
    const auto *b = reinterpret_cast<const uint8_t *>(&req[5]);
    uint8_t any = 0u;
    for (int i = 0; i < 6; ++i) {
        out_mac[i] = b[i];
        any |= b[i];
    }
    return any != 0u && (b[0] & 0x01u) == 0u; /* reject all-zero and multicast */
}

uint32_t v3d_target_hz() noexcept {
    return __atomic_load_n(&g.v3d_target_hz, __ATOMIC_RELAXED);
}
uint32_t arm_target_hz() noexcept {
    return __atomic_load_n(&g.arm_target_hz, __ATOMIC_RELAXED);
}

bool latest_temperature_millic(uint32_t *out_millic) noexcept {
    if (!out_millic) return false;
    const uint32_t mc = __atomic_load_n(&g.last_temp_millic, __ATOMIC_ACQUIRE);
    if (mc == 0u || mc >= 125000u) return false;
    *out_millic = mc;
    return true;
}

bool latest_pmic(uint64_t *out_uv, uint64_t *out_ua) noexcept {
    if (!__atomic_load_n(&g.pmic_ok, __ATOMIC_ACQUIRE)) return false;
    if (out_uv) *out_uv = __atomic_load_n(&g.pmic_uv, __ATOMIC_RELAXED);
    if (out_ua) *out_ua = __atomic_load_n(&g.pmic_ua, __ATOMIC_RELAXED);
    return true;
}

void query_telemetry(Telemetry &out) noexcept {
    mem_zero(&out, sizeof(out));
    out.board_rev = g.board_rev;
    out.arm_max_hz = g.arm_max_hz;
    out.v3d_max_hz = g.v3d_max_hz;
    if (!g.ready) return;
    query_u32(kTagGetClockRate, kClkArm, &out.arm_cur_hz);
    query_u32(kTagGetClockMeasured, kClkArm, &out.arm_meas_hz);
    query_u32(kTagGetClockRate, kClkV3d, &out.v3d_cur_hz);
    query_u32(kTagGetClockMeasured, kClkV3d, &out.v3d_meas_hz);
    query_u32(kTagGetTemperature, 0u, &out.temp_millic);
    query_no_id(kTagGetThrottled, &out.throttled);
}

void set_target_clocks(uint32_t arm_mhz, uint32_t v3d_mhz, uint32_t *actual_arm_mhz,
                       uint32_t *actual_v3d_mhz) noexcept {
    uint32_t a_hz = 0, v_hz = 0;
    /* Commit a new target only if the firmware accepted the set; while the thermal
     * watchdog holds safe clocks, the applied rate stays capped until restore. */
    if (arm_mhz > 0u) {
        const uint32_t target = clamp_mhz_to_hz(arm_mhz, g.arm_min_hz, g.arm_max_hz);
        uint32_t req = target;
        if (__atomic_load_n(&g.thermal_throttled, __ATOMIC_RELAXED) && req > kThermalSafeArmHz)
            req = kThermalSafeArmHz;
        if (set_clock_rate(kClkArm, req, 0u, &a_hz))
            __atomic_store_n(&g.arm_target_hz, target, __ATOMIC_RELAXED);
        else {
            klog("[RAVYN-MBOX] ARM clock set to %u MHz failed (target remains %u MHz)\n", req / 1000000u,
                 arm_target_hz() / 1000000u);
            (void)get_clock_rate(kClkArm, &a_hz);
        }
    } else {
        get_clock_rate(kClkArm, &a_hz);
    }
    if (v3d_mhz > 0u) {
        const uint32_t target = clamp_mhz_to_hz(v3d_mhz, g.v3d_min_hz, g.v3d_max_hz);
        uint32_t req = target;
        if (__atomic_load_n(&g.thermal_throttled, __ATOMIC_RELAXED) && req > kThermalSafeV3dHz)
            req = kThermalSafeV3dHz;
        if (set_clock_rate(kClkV3d, req, 0u, &v_hz))
            __atomic_store_n(&g.v3d_target_hz, target, __ATOMIC_RELAXED);
        else {
            klog("[RAVYN-MBOX] V3D clock set to %u MHz failed (target remains %u MHz)\n", req / 1000000u,
                 v3d_target_hz() / 1000000u);
            (void)get_clock_rate(kClkV3d, &v_hz);
        }
    } else {
        get_clock_rate(kClkV3d, &v_hz);
    }
    if (actual_arm_mhz) *actual_arm_mhz = a_hz / 1000000u;
    if (actual_v3d_mhz) *actual_v3d_mhz = v_hz / 1000000u;
}

} // namespace ravyn::mbox

namespace ravyn::fan {

namespace {

/* RP1 register blocks, as offsets from RP1 BAR1 (RP1 address 0x4000_0000), per the
 * Raspberry Pi rp1.dtsi / clk-rp1 / pinctrl-rp1 / pwm-rp1 sources. */
inline constexpr uint64_t kClocksOff = 0x18000u; /* clocks_main */
inline constexpr uint64_t kPwm1Off = 0x9c000u;   /* pwm1 */
inline constexpr uint64_t kIoBank2 = 0xd8000u;   /* io_bank0 + 0x8000 (GPIO34..53) */
inline constexpr uint64_t kPadsBank2 = 0xf8000u; /* pads_bank0 + 0x8000 */

inline constexpr uint32_t kClkPwm1Ctrl = 0x84u;
inline constexpr uint32_t kClkPwm1DivInt = 0x88u;
inline constexpr uint32_t kClkPwm1DivFrac = 0x8cu;
inline constexpr uint32_t kClkCtrlEnable = 1u << 11;
inline constexpr uint32_t kClkAuxSrcMask = 0x3e0u;
inline constexpr uint32_t kClkAuxXosc = 2u << 5; /* 50 MHz crystal */

inline constexpr uint32_t kGpio45Index = 45u - 34u;
inline constexpr uint32_t kGpioCtrl = kGpio45Index * 8u + 4u;
inline constexpr uint32_t kPadReg = 0x4u + kGpio45Index * 4u;

inline constexpr uint32_t kPwmGlobal = 0x00u;
inline constexpr uint32_t kPwmChan = 3u;
inline constexpr uint32_t kPwmCtrl = 0x14u + kPwmChan * 16u;
inline constexpr uint32_t kPwmRange = 0x18u + kPwmChan * 16u;
inline constexpr uint32_t kPwmDuty = 0x20u + kPwmChan * 16u;
inline constexpr uint32_t kPwmTach = 0x3cu; /* pwm-fan rpm-offset */
inline constexpr uint32_t kPwmUpdate = 1u << 31;
inline constexpr uint32_t kPwmCtrlInv = (1u << 8) | (1u << 0) | (1u << 3); /* FIFO_POP, M/S, inverted */
inline constexpr uint32_t kPwmRangeCounts = 2078u; /* 41566 ns period at 50 MHz, like Linux */

/* The policy (modes, controller, safeguard, stall) lives in fan_control.hpp; this file only drives the
 * hardware. Level is 0..255. */
MmioRegion g_pwm;
bool g_ready = false;
uint32_t g_level = 0xffffffffu;
fanctl::Controller g_ctl;
bool g_oc = false;
uint32_t g_flags = 0;
bool g_throttled = false;
uint32_t g_last_duty = 0u;
uint32_t g_last_rpm = 0u;
bool g_last_measured = false;

bool overclocked() noexcept {
    return mbox::arm_target_hz() > fanctl::kOverclockArmHz;
}

void set_level(uint32_t level) noexcept {
    if (level > 255u) level = 255u;
    g_pwm.wr32(kPwmDuty, kPwmRangeCounts * level / 255u);
    g_pwm.wr32(kPwmGlobal, g_pwm.rd32(kPwmGlobal) | kPwmUpdate);
    g_level = level;
}

} // namespace

bool init() noexcept {
    const uint64_t bar = eth::rp1_bar1_phys();
    if (!bar) {
        klog("[RAVYN-FAN] RP1 BAR1 unknown (Ethernet not up) -> fan left alone\n");
        return false;
    }
    MmioRegion clk{}, io{}, pads{};
    if (!clk.map(bar + kClocksOff, 0x1000u) || !io.map(bar + kIoBank2, 0x1000u) ||
        !pads.map(bar + kPadsBank2, 0x1000u) || !g_pwm.map(bar + kPwm1Off, 0x100u)) {
        klog("[RAVYN-FAN] failed to map RP1 clock/GPIO/PWM blocks\n");
        return false;
    }
    const uint32_t clk0 = clk.rd32(kClkPwm1Ctrl), div0 = clk.rd32(kClkPwm1DivInt);
    const uint32_t io0 = io.rd32(kGpioCtrl), pad0 = pads.rd32(kPadReg);
    const uint32_t g0 = g_pwm.rd32(kPwmGlobal), c0 = g_pwm.rd32(kPwmCtrl);

    /* clk_pwm1 = xosc / 1 = 50 MHz */
    clk.wr32(kClkPwm1Ctrl, (clk0 & ~(kClkAuxSrcMask | kClkCtrlEnable)) | kClkAuxXosc);
    clk.wr32(kClkPwm1DivInt, 1u);
    clk.wr32(kClkPwm1DivFrac, 0u);
    clk.wr32(kClkPwm1Ctrl, clk.rd32(kClkPwm1Ctrl) | kClkCtrlEnable);

    /* PWM1 channel 3: inverted trailing-edge M/S, start at full for a spin-up kick */
    g_pwm.wr32(kPwmCtrl, kPwmCtrlInv);
    g_pwm.wr32(kPwmRange, kPwmRangeCounts);
    g_pwm.wr32(kPwmDuty, kPwmRangeCounts);
    g_pwm.wr32(kPwmGlobal, g_pwm.rd32(kPwmGlobal) | (1u << kPwmChan) | kPwmUpdate);

    /* GPIO45 -> function 0 (pwm1), peripheral-driven output; pad: input on, output on, pull-down */
    pads.wr32(kPadReg, (pad0 & ~(0x80u | 0x0cu)) | 0x40u | 0x04u);
    io.wr32(kGpioCtrl, io0 & ~(0x1fu | 0x3000u | 0xc000u));
    g_level = 255u;

    klog(
        "[RAVYN-FAN] RP1 @0x%llx: clk_pwm1 ctrl 0x%x->0x%x div %u->1, gpio45 ctrl 0x%x->0x%x pad 0x%x->0x%x, "
        "pwm glob 0x%x->0x%x ch3 0x%x->0x%x tach=0x%x; spin-up at 100%%\n",
        static_cast<unsigned long long>(bar), clk0, clk.rd32(kClkPwm1Ctrl), div0, io0, io.rd32(kGpioCtrl),
        pad0, pads.rd32(kPadReg), g0, g_pwm.rd32(kPwmGlobal), c0, g_pwm.rd32(kPwmCtrl), g_pwm.rd32(kPwmTach));

    char arg[16] = {};
    const bool have_arg = kpi_PE_parse_boot_argn("malum_fan", arg, sizeof(arg) - 1) != 0;
    const uint32_t arm_hz = mbox::arm_target_hz();
    const fanctl::ModeChoice mc = fanctl::select_mode(have_arg ? arg : nullptr, arm_hz);
    g_oc = overclocked();
    g_ctl.reset(mc.mode, g_oc, static_cast<uint32_t>(now_usec() / 1000u));
    if (mc.unknown_arg)
        klog("[RAVYN-FAN] unknown malum_fan='%s', using %s\n", arg, fanctl::mode_name(mc.mode));
    if (g_ctl.target_millic() != 0u) {
        klog("[RAVYN-FAN] mode=%s target=%u C floor=%u/255 (%s: arm %u MHz)\n", fanctl::mode_name(mc.mode),
             g_ctl.target_millic() / 1000u, g_ctl.floor_level(), mc.from_arg ? "boot-arg" : "default",
             arm_hz / 1000000u);
    } else {
        klog("[RAVYN-FAN] mode=%s (%s: arm %u MHz)\n", fanctl::mode_name(mc.mode),
             mc.from_arg ? "boot-arg" : "default", arm_hz / 1000000u);
    }
    if (g_oc) klog("[RAVYN-FAN] overclocked: fan locks at 100%% from 68 C until 60 C\n");

    __atomic_store_n(&g_ready, true, __ATOMIC_RELEASE); /* the watchdog thread may already be polling */
    return true;
}

Sample update(bool temp_ok, uint32_t temp_millic, uint32_t now_ms, bool throttled) noexcept {
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return {};

    const bool oc = overclocked(); /* the V3D service can change the Arm target at runtime */
    if (oc != g_oc) {
        g_oc = oc;
        g_ctl.set_overclocked(oc);
        klog("[RAVYN-FAN] arm target now %u MHz -> 68 C fan lock %s\n", mbox::arm_target_hz() / 1000000u,
             oc ? "on" : "off");
    }

    const uint32_t tach = g_pwm.rd32(kPwmTach);
    const fanctl::Outputs out = g_ctl.step({now_ms, temp_ok, temp_millic, tach});
    if (out.duty != g_level) set_level(out.duty);

    const uint32_t rose = out.flags & ~g_flags, fell = g_flags & ~out.flags;
    if (rose & fanctl::kFlagStalled) klog("[RAVYN-FAN] stalled: duty>=30%% with tach 0 for 6 s -> 100%%\n");
    if (fell & fanctl::kFlagStalled) klog("[RAVYN-FAN] tach recovered (0x%x)\n", tach);
    if (out.log_now || throttled != g_throttled) {
        klog("[RAVYN-FAN] die=%u.%u C%s -> fan %u/255 tach=0x%x%s%s%s%s%s\n", temp_millic / 1000u,
             (temp_millic % 1000u) / 100u, temp_ok ? "" : " (read failed)", out.duty, tach,
             (out.flags & fanctl::kFlagSpinUp) ? " [spinup]" : "",
             (out.flags & fanctl::kFlagSafeguard) ? " [safeguard]" : "",
             (out.flags & fanctl::kFlagStalled) ? " [stalled]" : "",
             (out.flags & fanctl::kFlagTempFail) ? " [tempfail]" : "", throttled ? " [throttled]" : "");
    }
    g_flags = out.flags;
    g_throttled = throttled;
    const uint32_t rpm = fanctl::tach_rpm(tach);
    __atomic_store_n(&g_last_duty, out.duty, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_rpm, rpm, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_measured, tach != 0xFFFFFFFFu, __ATOMIC_RELEASE);
    return {true, out.duty, rpm, fanctl::stalled(out.flags)};
}

void query_telemetry(Telemetry &out) noexcept {
    mem_zero(&out, sizeof(out));
    (void)mbox::latest_temperature_millic(&out.temp_millic);
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return;
    out.active = true;
    out.automatic = true;
    out.measured = __atomic_load_n(&g_last_measured, __ATOMIC_ACQUIRE);
    out.duty = __atomic_load_n(&g_last_duty, __ATOMIC_RELAXED);
    out.tach_rpm = out.measured ? __atomic_load_n(&g_last_rpm, __ATOMIC_RELAXED) : 0u;
    out.controllable = false;
    out.manual = false;
    out.requested_rpm = 0u;
}

} // namespace ravyn::fan
