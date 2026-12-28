/* Clean-room BCM2712 VideoCore Property Mailbox implementation. */

#include "vc_mailbox.hpp"
#include "malum_platform.hpp"
#include "nvme_bcm2712.hpp"
#include "board_info.hpp"
#include "status_bcm2712.hpp"
#include "vma2_kpi.hpp"
#include "clock_policy.hpp"
#include "cpu_dvfs_governor.hpp"
#include "cpu_report.hpp"
#include "fan_control.hpp"
#include "mbox_protocol.hpp"
#include "pmic_rails.hpp"
#include "malum_v3d_service.hpp"

namespace malum::mbox {

namespace {

/* Verified BCM2712 physical addresses (bcm2712-rpi-5-b.dtb).
 * Low-RAM DMA arena at 0x06000000 is clear of EEPROM image (<0x05000000),
 * optional initramfs (0x08000000), and XNU RAM (0x40000000+). */
inline constexpr uint64_t kVcMboxPhys = 0x107c013880ULL;
inline constexpr uint64_t kMboxDmaPhys = 0x06000000ULL;

inline constexpr uint32_t kTagGetFirmwareRev = 0x00000001u;
inline constexpr uint32_t kTagGetBoardRev = 0x00010002u;
inline constexpr uint32_t kTagGetBoardMac = 0x00010003u;
inline constexpr uint32_t kTagGetBoardSerial = 0x00010004u;
inline constexpr uint32_t kTagGetClockRate = 0x00030002u;
inline constexpr uint32_t kTagGetVoltage = 0x00030003u;
inline constexpr uint32_t kTagGetMaxClockRate = 0x00030004u;
inline constexpr uint32_t kTagGetTemperature = 0x00030006u;
inline constexpr uint32_t kTagGetMinClockRate = 0x00030007u;
inline constexpr uint32_t kTagGetTurbo = 0x00030009u;
inline constexpr uint32_t kTagGetMaxTemp = 0x0003000au;
inline constexpr uint32_t kTagGetThrottled = 0x00030046u;
inline constexpr uint32_t kTagGetClockMeasured = 0x00030047u;
inline constexpr uint32_t kGencmdMaxString = board::kGencmdMaxString;
inline constexpr uint32_t kTagGetRtcReg = 0x00030087u;
inline constexpr uint32_t kTagSetRtcReg = 0x00038087u;
inline constexpr uint32_t kTagSetClockState = 0x00038001u;
inline constexpr uint32_t kTagSetClockRate = 0x00038002u;

struct State {
    bool ready;
    IOLock *lock;        /* serializes mailbox hardware transactions in call_property() */
    IOLock *policy_lock; /* serializes clocks policy, arm_governed, and coordinated clock writes */
    MmioRegion reg;
    MmioRegion dma;
    proto::SlotRing ring;
    uint32_t board_rev;
    clock_policy::Policy clocks;
    uint32_t arm_target_hz;  /* atomic mirror of clocks.requested.arm (configured target) */
    uint32_t v3d_target_hz;  /* atomic mirror of clocks.requested.v3d (configured target) */
    uint32_t arm_ceiling_hz; /* atomic mirror of clocks.limits(thermal_throttled).arm */
    uint32_t core_max_hz;
    bool arm_governed;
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

struct HwMboxOps {
    MmioRegion &reg;
    MmioRegion &dma;

    uint32_t rd_reg(uint32_t off) noexcept { return reg.rd32(off); }
    void wr_reg(uint32_t off, uint32_t val) noexcept { reg.wr32(off, val); }
    volatile uint32_t *dma_slot(uint32_t slot_offset) noexcept {
        return reinterpret_cast<volatile uint32_t *>(dma.raw() + slot_offset);
    }
    void barrier() noexcept { __asm__ volatile("dsb sy" ::: "memory"); }
    uint64_t now_us() noexcept { return now_usec(); }
    void pause() noexcept { __asm__ volatile("yield" ::: "memory"); }
};

/* Raspberry Pi firmware wiki, Mailbox property interface: drain any stale RX FIFO entries
 * before writing, rotate alternating 2 KiB DMA slots, verify the returned channel and
 * buffer address match the sent word, and use wall-clock microsecond timeouts. */
bool call_property_locked(uint32_t *words, uint32_t count, uint64_t timeout_us) noexcept {
    if (!g.ready || count < proto::kMinWords || count > proto::kMaxWords) return false;
    const uint32_t req_tag = words[2];
    HwMboxOps ops{g.reg, g.dma};
    proto::TransactionStats stats{};
    const bool ok = proto::transact(ops, g.ring, kMboxDmaPhys, words, count, timeout_us, &stats);
    if (!ok && !g_timeout_logged) {
        if (stats.tx_timeout) {
            g_timeout_logged = true;
            klog("[MALUM-MBOX] timeout waiting for mailbox full clear (tag=0x%08x)\n", req_tag);
        } else if (stats.rx_timeout) {
            g_timeout_logged = true;
            klog("[MALUM-MBOX] timeout waiting for property reply (tag=0x%08x drained=%u discarded=%u)\n",
                 req_tag, stats.drained, stats.discarded);
        }
    }
    return ok;
}

bool call_property(uint32_t *words, uint32_t count, uint64_t timeout_us = proto::kDefaultTimeoutUs) noexcept {
    if (!g.ready) return false;
    kpi_IOLockLock(g.lock);
    const bool ok = call_property_locked(words, count, timeout_us);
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

void publish_clock_mirrors_locked() noexcept {
    const bool hot = __atomic_load_n(&g.thermal_throttled, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g.arm_target_hz, g.clocks.requested.arm, __ATOMIC_RELEASE);
    __atomic_store_n(&g.v3d_target_hz, g.clocks.requested.v3d, __ATOMIC_RELEASE);
    __atomic_store_n(&g.arm_ceiling_hz, g.clocks.limits(hot).arm, __ATOMIC_RELEASE);
}

/* Applies the stored ARM/V3D targets. On failure the stored target becomes the clock
 * firmware reports, so the fan overclock policy never trusts a target that did not apply. */
bool apply_target_clocks(bool log_result) noexcept {
    /* Only adjust ARM and V3D clocks; never push BCM2712 CORE fabric clock. */
    kpi_IOLockLock(g.policy_lock);
    const bool hot = __atomic_load_n(&g.thermal_throttled, __ATOMIC_ACQUIRE);
    const bool governed = __atomic_load_n(&g.arm_governed, __ATOMIC_ACQUIRE);
    const auto writes = g.clocks.writes(hot, governed, true, true);
    uint32_t arm_actual = 0;
    bool arm_ok = true, v3d_ok = true;
    if (writes.arm != 0u) {
        arm_ok = set_clock_rate(kClkArm, writes.arm, 0u, &arm_actual);
        if (!arm_ok) {
            uint32_t cur = 0;
            const bool read = get_clock_rate(kClkArm, &cur);
            g.clocks.requested.arm = read ? cur : 0u;
            publish_clock_mirrors_locked();
            klog("[MALUM-MBOX] ARM clock set to %u MHz failed; target now %u MHz%s\n", writes.arm / 1000000u,
                 read ? cur / 1000000u : 0u, read ? "" : " (unread)");
        }
    }
    if (writes.v3d != 0u) {
        v3d_ok = set_clock_rate(kClkV3d, writes.v3d, 0u, nullptr);
        if (!v3d_ok) {
            uint32_t cur = 0;
            const bool read = get_clock_rate(kClkV3d, &cur);
            g.clocks.requested.v3d = read ? cur : 0u;
            publish_clock_mirrors_locked();
            klog("[MALUM-MBOX] V3D clock set to %u MHz failed; target now %u MHz%s\n", writes.v3d / 1000000u,
                 read ? cur / 1000000u : 0u, read ? "" : " (unread)");
        }
    }
    kpi_IOLockUnlock(g.policy_lock);
    udelay(2000u);
    if (log_result && arm_ok && writes.arm != 0u) {
        uint32_t meas = 0;
        get_clock_measured(kClkArm, &meas);
        klog("[MALUM-MBOX] ARM clock target=%u MHz -> actual=%u MHz (meas=%u MHz)\n", writes.arm / 1000000u,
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
            klog("[MALUM-PWR] %s now=%u has occurred=%u (flags=0x%x)\n", names[i], (sample & bit) ? 1u : 0u,
                 (g.throttle.sticky & bit) ? 1u : 0u, sample);
    }
    return true;
}

void lower_current_thread_priority() noexcept {
    constexpr uint32_t kThreadPrecedencePolicy = 3u; /* THREAD_PRECEDENCE_POLICY */
    const uint32_t importance = static_cast<uint32_t>(-10);
    (void)kpi_thread_policy_set(kpi_current_thread(), kThreadPrecedencePolicy, &importance, 1u);
}

/* Dedicated low-priority poller for slow telemetry (NVMe SMART and PMIC ADC gencmd),
 * kept completely out of thermal_watchdog_thread so 82 C thermal protection never blocks. */
void telemetry_poller_thread(void *) {
    lower_current_thread_priority();
    char *pmic_buf =
        g.pmic_period_s != 0u ? static_cast<char *>(kpi_IOMallocData(kGencmdMaxString)) : nullptr;
    poller::TelemetryPoller sched{};
    sched.reset(pmic_buf ? g.pmic_period_s : 0u);
    for (;;) {
        kpi_IOSleep(poller::kPollerTickMs);
        const auto act = sched.tick();
        v3d_svc::update_perf_stats();
        if (act.poll_nvme_smart) {
            const uint32_t now_ms = static_cast<uint32_t>(now_usec() / 1000u);
            nvme::poll_smart(now_ms);
        }
        if (act.poll_pmic_adc && pmic_buf) {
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
            const bool published = status::update_pmic(text);
            sched.on_pmic_result(ok, published);
        } else if (act.retry_pmic_publish && pmic_buf) {
            sched.on_pmic_publish_retry(status::update_pmic(pmic_buf));
        }
    }
}

void thermal_watchdog_thread(void *) {
    thermal::ThermalWatchdog wd{};
    bool bad_temp_logged = false;
    for (;;) {
        kpi_IOSleep(fanctl::kPollMs);
        const bool throttle_ok = poll_throttle();
        const uint32_t now_ms = static_cast<uint32_t>(now_usec() / 1000u);
        uint32_t raw_temp = 0u;
        const bool read_ok = get_temperature(&raw_temp);
        const auto step = wd.step(read_ok, raw_temp);
        if (step.implausible && !bad_temp_logged) {
            bad_temp_logged = true;
            klog("[MALUM-THERMAL] rejecting implausible die temp raw=0x%08x (%d mC), fail=%u/%u\n", raw_temp,
                 static_cast<int>(static_cast<int32_t>(raw_temp)), step.consecutive_failures,
                 wd.fail_safe_threshold);
        }
        if (step.temp_valid) {
            bad_temp_logged = false;
            if (step.temp_millic > 0)
                __atomic_store_n(&g.last_temp_millic, step.temp_millic_u, __ATOMIC_RELEASE);
        }
        bool hot = __atomic_load_n(&g.thermal_throttled, __ATOMIC_ACQUIRE);
        if (step.throttled != hot) {
            const bool next_hot = step.throttled;
            kpi_IOLockLock(g.policy_lock);
            __atomic_store_n(&g.thermal_throttled, next_hot, __ATOMIC_RELEASE);
            publish_clock_mirrors_locked();
            const bool governed = __atomic_load_n(&g.arm_governed, __ATOMIC_ACQUIRE);
            const auto cap = g.clocks.limits(next_hot);
            const auto writes = g.clocks.writes(next_hot, governed, true, true);
            const bool arm_ok = !writes.arm || set_clock_rate(kClkArm, writes.arm, 0u, nullptr);
            const bool v3d_ok = !writes.v3d || set_clock_rate(kClkV3d, writes.v3d, 0u, nullptr);
            kpi_IOLockUnlock(g.policy_lock);
            hot = next_hot;
            if (next_hot && step.fail_safe) {
                if (arm_ok && v3d_ok)
                    klog("[MALUM-THERMAL] %u consecutive temp failures -> fail-safe clocks (%u/%u MHz%s)\n",
                         step.consecutive_failures, cap.arm / 1000000u, cap.v3d / 1000000u,
                         governed ? ", dvfs-capped" : "");
                else
                    klog("[MALUM-THERMAL] %u consecutive temp failures -> fail-safe clock set FAILED "
                         "(arm=%s v3d=%s)\n",
                         step.consecutive_failures, arm_ok ? "ok" : "failed", v3d_ok ? "ok" : "failed");
            } else if (next_hot) {
                if (arm_ok && v3d_ok)
                    klog("[MALUM-THERMAL] die=%u.%u C >= 82.0 C -> safe clocks (%u/%u MHz%s)\n",
                         step.temp_millic_u / 1000u, (step.temp_millic_u % 1000u) / 100u, cap.arm / 1000000u,
                         cap.v3d / 1000000u, governed ? ", dvfs-capped" : "");
                else
                    klog("[MALUM-THERMAL] die=%u.%u C >= 82.0 C -> safe clock set FAILED (arm=%s v3d=%s)\n",
                         step.temp_millic_u / 1000u, (step.temp_millic_u % 1000u) / 100u,
                         arm_ok ? "ok" : "failed", v3d_ok ? "ok" : "failed");
            } else {
                if (arm_ok && v3d_ok)
                    klog("[MALUM-THERMAL] die=%u.%u C -> restored clocks (%u/%u MHz%s)\n",
                         step.temp_millic_u / 1000u, (step.temp_millic_u % 1000u) / 100u, cap.arm / 1000000u,
                         cap.v3d / 1000000u, governed ? ", dvfs-uncapped" : "");
                else
                    klog("[MALUM-THERMAL] die=%u.%u C -> clock restore FAILED\n", step.temp_millic_u / 1000u,
                         (step.temp_millic_u % 1000u) / 100u);
            }
        }
        const auto sample = fan::update(step.temp_valid, step.temp_millic_u, now_ms, hot);
        status::update(step.temp_valid, step.temp_millic_u, throttle_ok, g.throttle, hot, sample);
    }
}

} // namespace

bool init() noexcept {
    if (g.ready) return true;
    g.lock = kpi_IOLockAlloc();
    g.policy_lock = kpi_IOLockAlloc();
    if (!g.lock || !g.policy_lock || !ddc_init()) return false;
    if (!g.reg.map(kVcMboxPhys, 0x1000u) || !g.dma.map(kMboxDmaPhys, 0x1000u)) {
        klog("[MALUM-MBOX] failed to map VideoCore mailbox MMIO/DMA\n");
        return false;
    }
    g.ready = true;

    uint32_t arm_cur = 0, arm_meas = 0, v3d_cur = 0, core_cur = 0, emmc_cur = 0;
    uint32_t temp = 0, max_temp = 0;
    query_no_id(kTagGetBoardRev, &g.board_rev);
    query_u32(kTagGetClockRate, kClkArm, &arm_cur);
    query_u32(kTagGetClockMeasured, kClkArm, &arm_meas);
    query_u32(kTagGetMinClockRate, kClkArm, &g.clocks.arm.low);
    query_u32(kTagGetMaxClockRate, kClkArm, &g.clocks.arm.high);
    query_u32(kTagGetClockRate, kClkV3d, &v3d_cur);
    query_u32(kTagGetMinClockRate, kClkV3d, &g.clocks.v3d.low);
    query_u32(kTagGetMaxClockRate, kClkV3d, &g.clocks.v3d.high);
    query_u32(kTagGetClockRate, kClkCore, &core_cur);
    query_u32(kTagGetMaxClockRate, kClkCore, &g.core_max_hz);
    query_u32(kTagGetClockRate, kClkEmmc2, &emmc_cur);
    query_u32(kTagGetTemperature, 0u, &temp);
    query_u32(kTagGetMaxTemp, 0u, &max_temp);
    const bool throttle_ok = poll_throttle();

    klog("[MALUM-MBOX] BCM2712 rev=0x%x temp=%u.%u C (max=%u.%u C) throttled=0x%x%s\n", g.board_rev,
         temp / 1000u, (temp % 1000u) / 100u, max_temp / 1000u, (max_temp % 1000u) / 100u, g.throttle.raw,
         throttle_ok ? "" : " (read failed)");
    klog("[MALUM-MBOX] CLOCKS ARM=%u/%u MHz (meas=%u) V3D=%u/%u MHz CORE=%u/%u MHz EMMC2=%u MHz\n",
         arm_cur / 1000000u, g.clocks.arm.high / 1000000u, arm_meas / 1000000u, v3d_cur / 1000000u,
         g.clocks.v3d.high / 1000000u, core_cur / 1000000u, g.core_max_hz / 1000000u, emmc_cur / 1000000u);

    uint32_t req_arm_mhz = 0, req_v3d_mhz = 0;
    kpi_PE_parse_boot_argn("pi5_arm_mhz", &req_arm_mhz, sizeof(req_arm_mhz));
    kpi_PE_parse_boot_argn("pi5_v3d_mhz", &req_v3d_mhz, sizeof(req_v3d_mhz));

    g.clocks.start({req_arm_mhz, req_v3d_mhz});
    if (req_arm_mhz && static_cast<uint64_t>(req_arm_mhz) * 1000000ull != g.clocks.requested.arm)
        klog("[MALUM-MBOX] pi5_arm_mhz=%u MHz clamped to %u MHz (range %u..%u MHz)\n", req_arm_mhz,
             g.clocks.requested.arm / 1000000u, g.clocks.arm.low / 1000000u, g.clocks.arm.high / 1000000u);
    if (req_v3d_mhz && static_cast<uint64_t>(req_v3d_mhz) * 1000000ull != g.clocks.requested.v3d)
        klog("[MALUM-MBOX] pi5_v3d_mhz=%u MHz clamped to %u MHz (range %u..%u MHz)\n", req_v3d_mhz,
             g.clocks.requested.v3d / 1000000u, g.clocks.v3d.low / 1000000u, g.clocks.v3d.high / 1000000u);
    publish_clock_mirrors_locked();

    uint32_t pmic_s = 30u;
    kpi_PE_parse_boot_argn("malum_pmic_s", &pmic_s, sizeof(pmic_s));
    if (pmic_s != 0u && pmic_s < 5u) pmic_s = 5u;
    g.pmic_period_s = pmic_s;

    apply_target_clocks(true);
    klog("[MALUM-MBOX] Starting thermal watchdog thread...\n");
    kpi_IOCreateThread(thermal_watchdog_thread, nullptr);
    klog("[MALUM-MBOX] Starting low-priority telemetry poller thread...\n");
    kpi_IOCreateThread(telemetry_poller_thread, nullptr);
    cpu_dvfs_start();
    klog("[MALUM-MBOX] Mailbox ready!\n");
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
    if (clk_id == kClkArm) cpu_report::acknowledged(req[6]);
    if (actual_hz) *actual_hz = req[6];
    return true;
}

bool get_clock_rate(uint32_t clk_id, uint32_t *out_hz) noexcept {
    return query_u32(kTagGetClockRate, clk_id, out_hz);
}

bool get_max_clock_rate(uint32_t clk_id, uint32_t *out_hz) noexcept {
    return query_u32(kTagGetMaxClockRate, clk_id, out_hz);
}

bool get_min_clock_rate(uint32_t clk_id, uint32_t *out_hz) noexcept {
    return query_u32(kTagGetMinClockRate, clk_id, out_hz);
}

bool get_clock_measured(uint32_t clk_id, uint32_t *out_hz) noexcept {
    return query_u32(kTagGetClockMeasured, clk_id, out_hz);
}

bool get_temperature(uint32_t *out_millic) noexcept {
    return query_u32(kTagGetTemperature, 0u, out_millic);
}

static FbAllocDiag g_fb_diag{};
const FbAllocDiag &last_fb_alloc_diag() noexcept {
    return g_fb_diag;
}

uint32_t restore_v3d_clock() noexcept {
    if (!g.ready) return 0;
    kpi_IOLockLock(g.policy_lock);
    const uint32_t target = g.clocks.limits(__atomic_load_n(&g.thermal_throttled, __ATOMIC_ACQUIRE)).v3d;
    uint32_t actual = 0;
    if (target) set_clock_rate(kClkV3d, target, 0, &actual);
    kpi_IOLockUnlock(g.policy_lock);
    return actual;
}

bool blank_screen_on_display(uint32_t index, bool blank) noexcept {
    if (!g.ready || index > 1) return false;
    // The firmware display selection is global. Restore it even if blanking fails.
    auto set = [](uint32_t tag, uint32_t value) {
        uint32_t req[7] = {28u, 0u, tag, 4u, 4u, value, 0u};
        return call_property_locked(req, 7u, proto::kDefaultTimeoutUs) &&
               board::tag_reply(req[4], 4u, tag, req[2], 4u, req[3]);
    };
    kpi_IOLockLock(g.lock);
    const bool done = set(0x48013, index) && set(0x40002, blank);
    const bool restored = set(0x48013, 0);
    kpi_IOLockUnlock(g.lock);
    return done && restored;
}

bool query_display_count(uint32_t &count) noexcept {
    uint32_t req[7] = {28u, 0u, 0x40013, 4u, 0u, 0u, 0u};
    if (!call_property(req, 7u) || !board::tag_reply(req[4], 4u, 0x40013, req[2], 4u, req[3])) return false;
    count = req[5];
    return true;
}

bool get_display_settings(uint32_t index, DisplaySettings &settings) noexcept {
    // The first payload word selects the display without changing SET_DISPLAY_NUM.
    // Raspberry Pi Linux uses GET_DISPLAY_SETTINGS with a 64-byte value buffer.
    constexpr uint32_t kPayloadBytes = 64u;
    uint32_t req[6u + kPayloadBytes / sizeof(uint32_t)] = {
        sizeof(req), 0u, 0x00040014u, kPayloadBytes, 0u, index,
    };
    if (!call_property(req, sizeof(req) / sizeof(req[0]))) return false;
    const uint32_t bytes = req[4] & 0x7fffffffu;
    if ((req[4] & 0x80000000u) == 0u || bytes < 7u * sizeof(uint32_t) || bytes > kPayloadBytes ||
        req[5] != index)
        return false;
    settings = {req[6], req[7], req[8], req[9], req[10], req[11]};
    return true;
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
    g_fb_diag = {width,  height, double_buffer, ok,      req[1],  req[4],
                 req[5], req[6], req[27],       req[28], req[29], req[33]};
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
    const uint32_t w = req[5] ? req[5] : width;
    const uint32_t h = req[6] ? req[6] : height;
    /* A Pi 500+ at 1080p echoed depth 32 with a 16-bit pitch (Pectin 6c8b2e9): check the echoed
     * depth, the pitch and that the rows fit the allocation before anyone draws into it. */
    if (pa == 0ULL || fb_size == 0u || pitch == 0u || req[20] != depth || (pitch & 3u) != 0u ||
        static_cast<uint64_t>(pitch) * 8u < static_cast<uint64_t>(w) * depth ||
        static_cast<uint64_t>(pitch) * h > fb_size) {
        if (double_buffer) {
            return alloc_framebuffer(width, height, depth, out, false);
        }
        return false;
    }

    out.phys_addr = pa;
    out.size = fb_size;
    out.width = w;
    out.height = h;
    out.virtual_height = req[11] ? req[11] : out.height;
    out.pitch = pitch;
    out.depth = depth;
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

bool get_display_id(uint32_t index, uint32_t &id) noexcept {
    if (!g.ready) return false;
    uint32_t req[7] = {28u, 0u, 0x00040016u, 4u, 4u, index, 0u};
    if (!call_property(req, 7u) || !board::tag_reply(req[4], 0u, 0x00040016u, req[2], 4u, req[3]))
        return false;
    id = req[5];
    return true;
}

bool get_physical_wh(uint32_t *out_w, uint32_t *out_h) noexcept {
    if (!g.ready || !out_w || !out_h) return false;
    uint32_t req[8] = {32u, 0u, 0x00040003u, 8u, 0u, 0u, 0u, 0u};
    if (!call_property(req, 8u) || !board::tag_reply(req[4], 8u, 0x00040003u, req[2], 8u, req[3]))
        return false;
    *out_w = req[5];
    *out_h = req[6];
    return (*out_w > 0u && *out_h > 0u);
}

namespace {
bool edid_block_ok(uint32_t block_num, const uint8_t *b) noexcept {
    return block_num == 0u ? edid_header_ok(b) : (b[0] != 0u && edid_sum_ok(b));
}
} // namespace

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
            return true;
        }
    }
    return false;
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

    static_assert(board::kGencmdWords * 4u <= proto::kSlotBytes, "gencmd request must fit a 2 KiB DMA slot");
    uint32_t req[board::kGencmdWords];
    if (!board::build_gencmd_request(cmd, req)) return false;
    if (!call_property(req, board::kGencmdWords, proto::kGencmdTimeoutUs)) return false;
    return board::parse_gencmd_reply(req, out, out_len, out_status);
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
    if (mc == 0u || mc > static_cast<uint32_t>(thermal::kMaxPlausibleMilliC)) return false;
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
    out.arm_max_hz = g.clocks.arm.high;
    out.v3d_max_hz = g.clocks.v3d.high;
    if (!g.ready) return;
    query_u32(kTagGetClockRate, kClkArm, &out.arm_cur_hz);
    query_u32(kTagGetClockMeasured, kClkArm, &out.arm_meas_hz);
    query_u32(kTagGetClockRate, kClkV3d, &out.v3d_cur_hz);
    query_u32(kTagGetClockMeasured, kClkV3d, &out.v3d_meas_hz);
    query_u32(kTagGetTemperature, 0u, &out.temp_millic);
    query_no_id(kTagGetThrottled, &out.throttled);
}

bool set_target_clocks(uint32_t arm_mhz, uint32_t v3d_mhz, uint32_t *actual_arm_mhz,
                       uint32_t *actual_v3d_mhz) noexcept {
    if (!g.ready) return false;
    bool accepted = true;
    uint32_t a_hz = 0, v_hz = 0;
    /* Commit a new target only if the firmware accepted the set (or, while DVFS owns
     * the ARM PLL, update the ceiling directly for the governor). */
    kpi_IOLockLock(g.policy_lock);
    const bool hot = __atomic_load_n(&g.thermal_throttled, __ATOMIC_ACQUIRE);
    const bool governed = __atomic_load_n(&g.arm_governed, __ATOMIC_ACQUIRE);
    if (arm_mhz > 0u) {
        const uint32_t target = g.clocks.arm.from_mhz(arm_mhz);
        if (governed) {
            g.clocks.requested.arm = target;
            publish_clock_mirrors_locked();
            (void)get_clock_rate(kClkArm, &a_hz);
        } else {
            uint32_t req = target;
            if (hot && req > clock_policy::kThermalSafeArmHz) req = clock_policy::kThermalSafeArmHz;
            if (set_clock_rate(kClkArm, req, 0u, &a_hz)) {
                g.clocks.requested.arm = target;
                publish_clock_mirrors_locked();
            } else {
                accepted = false;
                klog("[MALUM-MBOX] ARM clock set to %u MHz failed (target remains %u MHz)\n", req / 1000000u,
                     g.clocks.requested.arm / 1000000u);
                (void)get_clock_rate(kClkArm, &a_hz);
            }
        }
    } else {
        (void)get_clock_rate(kClkArm, &a_hz);
    }
    if (v3d_mhz > 0u) {
        const uint32_t target = g.clocks.v3d.from_mhz(v3d_mhz);
        uint32_t req = target;
        if (hot && req > clock_policy::kThermalSafeV3dHz) req = clock_policy::kThermalSafeV3dHz;
        if (set_clock_rate(kClkV3d, req, 0u, &v_hz)) {
            g.clocks.requested.v3d = target;
            publish_clock_mirrors_locked();
        } else {
            accepted = false;
            klog("[MALUM-MBOX] V3D clock set to %u MHz failed (target remains %u MHz)\n", req / 1000000u,
                 g.clocks.requested.v3d / 1000000u);
            (void)get_clock_rate(kClkV3d, &v_hz);
        }
    } else {
        (void)get_clock_rate(kClkV3d, &v_hz);
    }
    kpi_IOLockUnlock(g.policy_lock);
    if (actual_arm_mhz) *actual_arm_mhz = a_hz / 1000000u;
    if (actual_v3d_mhz) *actual_v3d_mhz = v_hz / 1000000u;
    return accepted && a_hz && v_hz;
}

/* ---- Cortex-A76 CPU DVFS governor (ported from Pectin by Cosmo; used with permission) ----
 *
 * Default OFF; enabled with boot-arg malum_dvfs=1.
 * Respects Malum's configured ARM overclock target (pi5_arm_mhz / firmware max, e.g. 3100 MHz),
 * the thermal watchdog's 82 C -> 2400 MHz drop (72 C restore), and keeps arm_target_hz() at the
 * configured target so the fan controller's 68 C overclock safeguard lock stays in charge. */
namespace {

namespace dv = malum::dvfs;

constexpr uint32_t kDvfsBootHoldMs = 60000u;
constexpr uint32_t kDvfsPublishMs = 2000u;
constexpr uint32_t kDvfsSummaryMs = 60000u;
constexpr uint32_t kDvfsHoldCheckMs = 200u;
constexpr uint32_t kDvfsDefaultBoostMs = 350u;
constexpr uint32_t kDvfsMaxCpus = 8u;
constexpr uint32_t kDvfsMaxFailures = 20u;
constexpr uint32_t kDvfsSkipTurbo = 0u; /* let firmware follow with turbo */
constexpr int kProcessorCpuLoadInfo = 2;
constexpr uint32_t kCpuStateIdle = 2u;
constexpr uint64_t kSysTimerPhys = 0x107c003000ULL; /* BCM2712 1 MHz system timer */
constexpr uint32_t kSysTimerClo = 0x04u;

struct DvfsProbe {
    uint32_t req_hz, ack_hz, rate_hz, meas_hz, v3d_hz, core_hz, turbo, volt_uv;
    uint32_t v3d_fw_hz;
    bool v3d_ok;
    uint64_t set_us;
    uint64_t loop_ticks;
    uint64_t counter_hz;
    bool set_ok;
};

struct DvfsState {
    bool enabled;
    uint32_t sample_ms;
    dv::Table table;
    dv::Params params;
    dv::State st;
    uint32_t cur_hz;
    uint64_t transitions;
    uint64_t set_failures;
    uint32_t consecutive_failures;
    uint64_t v3d_restores;
    uint64_t tis_ns[dv::kMaxLevels];
    uint32_t prev_idle[kDvfsMaxCpus];
    uint32_t ncpu;
    uint64_t tick_ns;
    uint64_t prev_sample_ns;
    uint64_t prev_tis_ns;
    uint64_t load_weighted;
    uint64_t load_ms;
    uint32_t load_peak;
    char state[48];
    char selftest[256];
    MmioRegion systimer;
    IOLock *wake_lock;
    uint32_t boost_ms;
    uint64_t boost_until_ns;
    bool boost_wake_pending;
};

DvfsState gd{};
char g_tis_text[dv::kMaxLevels * 14u];

uint64_t dvfs_now_nsec() noexcept {
    uint64_t abstime = 0, ns = 0;
    kpi_clock_get_uptime(&abstime);
    kpi_absolutetime_to_nanoseconds(abstime, &ns);
    return ns;
}

inline uint64_t dvfs_cntvct() noexcept {
    uint64_t v;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(v)::"memory");
    return v;
}

inline uint64_t dvfs_cntfrq() noexcept {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 54000000ULL;
}

void dvfs_set_state_text(const char *text) noexcept {
    uint32_t i = 0;
    for (; text[i] && i + 1u < sizeof(gd.state); ++i)
        gd.state[i] = text[i];
    gd.state[i] = '\0';
}

uint32_t dvfs_ceiling_hz() noexcept {
    return __atomic_load_n(&g.arm_ceiling_hz, __ATOMIC_ACQUIRE);
}

bool dvfs_read_idle_ticks(uint32_t cpu, uint32_t *out) noexcept {
    void *proc = kpi_cpu_to_processor(static_cast<int>(cpu));
    if (!proc) return false;
    int info[4] = {0, 0, 0, 0};
    uint32_t count = 4u;
    void *host = nullptr;
    if (kpi_processor_info(proc, kProcessorCpuLoadInfo, &host, info, &count) != 0 || count < 4u) return false;
    *out = static_cast<uint32_t>(info[kCpuStateIdle]);
    return true;
}

uint32_t dvfs_sample_busiest(uint64_t now_ns) noexcept {
    const uint64_t elapsed = now_ns - gd.prev_sample_ns;
    gd.prev_sample_ns = now_ns;
    uint32_t busiest = 0u;
    for (uint32_t c = 0; c < gd.ncpu; ++c) {
        uint32_t idle = 0u;
        if (!dvfs_read_idle_ticks(c, &idle)) {
            busiest = 1000u;
            continue;
        }
        const uint32_t l = dv::load_permille(gd.prev_idle[c], idle, gd.tick_ns, elapsed);
        gd.prev_idle[c] = idle;
        if (l > busiest) busiest = l;
    }
    const uint64_t ms = elapsed / 1000000u;
    gd.load_weighted += static_cast<uint64_t>(busiest) * ms;
    gd.load_ms += ms;
    if (busiest > gd.load_peak) gd.load_peak = busiest;
    return busiest;
}

void dvfs_account_time(uint64_t now_ns) noexcept {
    const uint32_t i = gd.st.idx < gd.table.count ? gd.st.idx : 0u;
    gd.tis_ns[i] += now_ns - gd.prev_tis_ns;
    gd.prev_tis_ns = now_ns;
}

bool dvfs_set_hz(uint32_t hz, uint32_t skip_turbo, uint32_t *ack_out, bool release = false) noexcept {
    kpi_IOLockLock(g.policy_lock);
    const bool hot = __atomic_load_n(&g.thermal_throttled, __ATOMIC_ACQUIRE);
    const uint32_t ceiling = g.clocks.limits(hot).arm;
    if (release || (ceiling && hz > ceiling)) hz = ceiling;
    uint32_t ack = 0u;
    const bool called = hz != 0u && set_clock_rate(kClkArm, hz, skip_turbo, &ack);
    if (release) __atomic_store_n(&g.arm_governed, false, __ATOMIC_RELEASE);
    kpi_IOLockUnlock(g.policy_lock);
    if (ack_out) *ack_out = called ? ack : 0u;
    if (called && ack != 0u) {
        if (ack != gd.cur_hz) ++gd.transitions;
        __atomic_store_n(&gd.cur_hz, ack, __ATOMIC_RELEASE);
        gd.st.idx = dv::index_of_rate(gd.table, ack);
    }
    if (!called || !dv::ack_accepted(hz, ack)) {
        ++gd.set_failures;
        ++gd.consecutive_failures;
        if (gd.set_failures <= 4u)
            klog("[MALUM-DVFS] SET_CLOCK_RATE(ARM, %u MHz) not honoured: call=%u ack=%u MHz\n", hz / 1000000u,
                 called ? 1u : 0u, ack / 1000000u);
        return false;
    }
    gd.consecutive_failures = 0u;
    return true;
}

bool dvfs_keep_v3d(uint32_t *fw_hz_out) noexcept {
    kpi_IOLockLock(g.policy_lock);
    const bool hot = __atomic_load_n(&g.thermal_throttled, __ATOMIC_ACQUIRE);
    const uint32_t want = g.clocks.limits(hot).v3d;
    uint32_t cur = 0u;
    (void)get_clock_rate(kClkV3d, &cur);
    const bool restore = want && cur && !dv::ack_exact(want, cur);
    uint32_t ack = cur;
    if (restore) (void)set_clock_rate(kClkV3d, want, 0u, &ack);
    kpi_IOLockUnlock(g.policy_lock);
    if (fw_hz_out) *fw_hz_out = cur;
    if (!restore) return !want || (cur && dv::ack_exact(want, cur));
    ++gd.v3d_restores;
    if (gd.v3d_restores <= 4u)
        klog("[MALUM-DVFS] V3D was %u MHz after ARM change; requested %u MHz -> %u MHz\n", cur / 1000000u,
             want / 1000000u, ack / 1000000u);
    return dv::ack_exact(want, ack);
}

uint64_t dvfs_time_loop_ticks() noexcept {
    uint64_t best = ~0ull;
    for (uint32_t run = 0; run < 6u; ++run) {
        uint64_t iters = 1ull << 20;
        const bool irq = kpi_ml_set_interrupts_enabled(false);
        __asm__ volatile("isb" ::: "memory");
        const uint64_t t0 = dvfs_cntvct();
        __asm__ volatile(".p2align 4\n"
                         "1: subs %0, %0, #1\n\t"
                         "b.ne 1b\n\t"
                         "isb"
                         : "+r"(iters)
                         :
                         : "cc", "memory");
        const uint64_t t1 = dvfs_cntvct();
        kpi_ml_set_interrupts_enabled(irq);
        if (run > 0u && t1 > t0 && (t1 - t0) < best) best = t1 - t0;
    }
    return best;
}

uint64_t dvfs_measure_counter_hz() noexcept {
    if (!gd.systimer.valid()) return 0u;
    const uint64_t guard = dvfs_cntvct() + dvfs_cntfrq();
    const uint32_t s0 = gd.systimer.rd32(kSysTimerClo);
    uint32_t s = s0;
    while ((s = gd.systimer.rd32(kSysTimerClo)) == s0) {
        if (dvfs_cntvct() > guard) return 0u;
    }
    const uint64_t c0 = dvfs_cntvct();
    const uint32_t start = s;
    uint64_t c1 = c0;
    while (static_cast<uint32_t>(gd.systimer.rd32(kSysTimerClo) - start) < 10000u) {
        c1 = dvfs_cntvct();
        if (c1 > guard) return 0u;
    }
    c1 = dvfs_cntvct();
    return (c1 - c0) * 100u;
}

void dvfs_probe_level(uint32_t hz, DvfsProbe &p) noexcept {
    mem_zero(&p, sizeof(p));
    p.req_hz = hz;
    const uint64_t f = dvfs_cntfrq();
    const uint64_t t0 = dvfs_cntvct();
    p.set_ok = dvfs_set_hz(hz, kDvfsSkipTurbo, &p.ack_hz);
    p.set_us = ((dvfs_cntvct() - t0) * 1000000ull) / f;
    p.v3d_ok = dvfs_keep_v3d(&p.v3d_fw_hz);
    kpi_IOSleep(20u);
    query_u32(kTagGetClockRate, kClkArm, &p.rate_hz);
    query_u32(kTagGetClockMeasured, kClkArm, &p.meas_hz);
    query_u32(kTagGetClockRate, kClkV3d, &p.v3d_hz);
    query_u32(kTagGetClockRate, kClkCore, &p.core_hz);
    query_u32(kTagGetTurbo, 0u, &p.turbo);
    if (!query_u32(kTagGetVoltage, 1u, &p.volt_uv) || p.volt_uv == 0x80000000u) p.volt_uv = 0u;
    p.loop_ticks = dvfs_time_loop_ticks();
    p.counter_hz = dvfs_measure_counter_hz();
    const uint64_t loop_mhz = p.loop_ticks ? ((1ull << 20) * f) / p.loop_ticks / 1000000u : 0u;
    klog("[MALUM-DVFS] probe %u MHz: set=%u ack=%u MHz (%llu us) rate=%u meas=%u MHz "
         "V3D=%u (fw %u) CORE=%u MHz turbo=%u Vcore=%u uV loop=%llu ticks "
         "(~%llu MHz at 1 it/cycle) counter=%llu Hz\n",
         hz / 1000000u, p.set_ok ? 1u : 0u, p.ack_hz / 1000000u, static_cast<unsigned long long>(p.set_us),
         p.rate_hz / 1000000u, p.meas_hz / 1000000u, p.v3d_hz / 1000000u, p.v3d_fw_hz / 1000000u,
         p.core_hz / 1000000u, p.turbo, p.volt_uv, static_cast<unsigned long long>(p.loop_ticks),
         static_cast<unsigned long long>(loop_mhz), static_cast<unsigned long long>(p.counter_hz));
}

inline uint64_t dvfs_absdiff(uint64_t a, uint64_t b) noexcept {
    return a > b ? a - b : b - a;
}

bool dvfs_self_test() noexcept {
    const uint32_t hi_idx = dv::cap_index(gd.table, dvfs_ceiling_hz());
    const uint32_t lo = gd.table.hz[0];
    const uint32_t hi = gd.table.hz[hi_idx];
    if (hi <= lo) {
        dv::append_str(gd.selftest, sizeof(gd.selftest), 0u, "FAIL: ceiling leaves only one ARM level");
        klog("[MALUM-DVFS] self-test %s\n", gd.selftest);
        return false;
    }
    const uint32_t mid = gd.table.hz[hi_idx / 2u];
    uint32_t core_before = 0u;
    get_clock_rate(kClkCore, &core_before);

    DvfsProbe pl{}, pm{}, ph{};
    const char *why = nullptr;
    for (uint32_t attempt = 0; attempt < 3u; ++attempt) {
        if (attempt > 0u) kpi_IOSleep(250u);
        dvfs_probe_level(lo, pl);
        const bool mid_used = (attempt == 0u) && hi_idx > 1u && mid != lo && mid != hi;
        if (mid_used) dvfs_probe_level(mid, pm);
        dvfs_probe_level(hi, ph);

        if (mid_used && !(pm.set_ok && dv::ack_exact(mid, pm.ack_hz))) {
            dv::collapse_to_endpoints(gd.table);
            gd.st.idx = dv::index_of_rate(gd.table, gd.cur_hz);
            klog("[MALUM-DVFS] firmware answered %u MHz for %u MHz: using only %u and %u MHz\n",
                 pm.ack_hz / 1000000u, mid / 1000000u, gd.table.hz[0] / 1000000u, gd.table.hz[1] / 1000000u);
        }

        why = nullptr;
        bool retryable = false;
        if (!pl.set_ok || !ph.set_ok)
            why = "SET_CLOCK_RATE was not honoured";
        else if (!dv::ack_exact(lo, pl.ack_hz))
            why = "the firmware did not lower the ARM clock";
        else if (pl.meas_hz != 0u && !dv::ack_exact(lo, pl.meas_hz)) {
            why = "measured clock at the lowest level is not the requested one";
            retryable = true;
        } else if (!pl.v3d_ok || !ph.v3d_ok)
            why = "V3D could not be kept at the kext's rate";
        else if (core_before != 0u && (pl.core_hz != core_before || ph.core_hz != core_before))
            why = "the CORE clock moved with the ARM clock";
        else if (pl.meas_hz != 0u && dvfs_absdiff(pl.meas_hz, pl.ack_hz) * 20u > pl.ack_hz) {
            why = "measured clock at the lowest level differs >5% from the acknowledged rate";
            retryable = true;
        } else if (pl.loop_ticks == 0u || ph.loop_ticks == 0u) {
            why = "loop timing failed";
            retryable = true;
        } else if (pl.counter_hz && ph.counter_hz &&
                   dvfs_absdiff(pl.counter_hz, ph.counter_hz) * 1000u > ph.counter_hz) {
            why = "system counter rate changed with the ARM clock";
            retryable = true;
        } else if (pl.meas_hz && ph.meas_hz && ph.meas_hz > pl.meas_hz) {
            const uint64_t lhs = pl.loop_ticks * static_cast<uint64_t>(pl.meas_hz / 1000u);
            const uint64_t rhs = ph.loop_ticks * static_cast<uint64_t>(ph.meas_hz / 1000u);
            if (dvfs_absdiff(lhs, rhs) * 20u > rhs * 3u) {
                why = "loop speed does not follow the measured clock";
                retryable = true;
            }
        }
        if (!why || !retryable) break;
        klog("[MALUM-DVFS] self-test attempt %u transient (%s), retrying...\n", attempt + 1u, why);
    }

    uint32_t pos = 0;
    char *st = gd.selftest;
    const uint32_t cap = sizeof(gd.selftest);
    pos = dv::append_str(st, cap, pos, why ? "FAIL: " : "pass: ");
    pos = dv::append_dec(st, cap, pos, pl.ack_hz / 1000000u);
    pos = dv::append_str(st, cap, pos, "/");
    pos = dv::append_dec(st, cap, pos, ph.ack_hz / 1000000u);
    pos = dv::append_str(st, cap, pos, " MHz loop ratio x1000=");
    pos = dv::append_dec(st, cap, pos, ph.loop_ticks ? (pl.loop_ticks * 1000u) / ph.loop_ticks : 0u);
    pos = dv::append_str(st, cap, pos, " Vcore uV=");
    pos = dv::append_dec(st, cap, pos, pl.volt_uv);
    pos = dv::append_str(st, cap, pos, "/");
    pos = dv::append_dec(st, cap, pos, ph.volt_uv);
    pos = dv::append_str(st, cap, pos, " turbo=");
    pos = dv::append_dec(st, cap, pos, pl.turbo);
    pos = dv::append_str(st, cap, pos, "/");
    pos = dv::append_dec(st, cap, pos, ph.turbo);
    pos = dv::append_str(st, cap, pos, " V3D fw/kept MHz=");
    pos = dv::append_dec(st, cap, pos, pl.v3d_fw_hz / 1000000u);
    pos = dv::append_str(st, cap, pos, "/");
    pos = dv::append_dec(st, cap, pos, pl.v3d_hz / 1000000u);
    pos = dv::append_str(st, cap, pos, " CORE MHz=");
    pos = dv::append_dec(st, cap, pos, pl.core_hz / 1000000u);
    pos = dv::append_str(st, cap, pos, " levels=");
    pos = dv::append_dec(st, cap, pos, gd.table.count);
    pos = dv::append_str(st, cap, pos, " set us=");
    pos = dv::append_dec(st, cap, pos, pl.set_us);
    pos = dv::append_str(st, cap, pos, "/");
    pos = dv::append_dec(st, cap, pos, ph.set_us);
    if (why) {
        pos = dv::append_str(st, cap, pos, " (");
        pos = dv::append_str(st, cap, pos, why);
        (void)dv::append_str(st, cap, pos, ")");
    }
    klog("[MALUM-DVFS] self-test %s\n", gd.selftest);
    return why == nullptr;
}

void dvfs_publish() noexcept {
    IOService *pe = kpi_IOService_getPlatform();
    if (!pe) return;
    uint32_t meas = 0u;
    get_clock_measured(kClkArm, &meas);
    kpi_IORegistryEntry_setPropStr(pe, "Pi5CPUDVFS", gd.state);
    kpi_IORegistryEntry_setPropU64(pe, "Pi5CPUFrequencyHz", __atomic_load_n(&gd.cur_hz, __ATOMIC_ACQUIRE),
                                   64u);
    kpi_IORegistryEntry_setPropU64(pe, "Pi5CPUMeasuredFrequencyHz", meas, 64u);
    kpi_IORegistryEntry_setPropU64(pe, "Pi5CPUFrequencyMinHz", g.clocks.arm.low, 64u);
    kpi_IORegistryEntry_setPropU64(pe, "Pi5CPUFrequencyMaxHz", g.clocks.arm.high, 64u);
    kpi_IORegistryEntry_setPropU64(pe, "Pi5CPUFrequencyCeilingHz", dvfs_ceiling_hz(), 64u);
    kpi_IORegistryEntry_setPropU64(pe, "Pi5CPUFrequencyTransitions", gd.transitions, 64u);
    kpi_IORegistryEntry_setPropU64(pe, "Pi5CPUDVFSSetFailures", gd.set_failures, 64u);
    kpi_IORegistryEntry_setPropU64(pe, "Pi5CPUDVFSV3DRestores", gd.v3d_restores, 64u);
    (void)dv::format_time_in_state(gd.table, gd.tis_ns, g_tis_text, sizeof(g_tis_text));
    kpi_IORegistryEntry_setPropStr(pe, "Pi5CPUTimeInStateSeconds", g_tis_text);
    if (gd.selftest[0]) kpi_IORegistryEntry_setPropStr(pe, "Pi5CPUDVFSSelfTest", gd.selftest);
}

void dvfs_summary() noexcept {
    uint32_t meas = 0u, temp = 0u;
    get_clock_measured(kClkArm, &meas);
    get_temperature(&temp);
    const uint64_t avg = gd.load_ms ? gd.load_weighted / gd.load_ms : 0u;
    (void)dv::format_time_in_state(gd.table, gd.tis_ns, g_tis_text, sizeof(g_tis_text));
    klog("[MALUM-DVFS] %s arm=%u MHz meas=%u MHz ceiling=%u MHz busiest-cpu load avg=%llu.%llu%% "
         "peak=%u.%u%% transitions=%llu set-failures=%llu v3d-restores=%llu die=%u.%u C tis[s] %s\n",
         gd.state, gd.cur_hz / 1000000u, meas / 1000000u, dvfs_ceiling_hz() / 1000000u,
         static_cast<unsigned long long>(avg / 10u), static_cast<unsigned long long>(avg % 10u),
         gd.load_peak / 10u, gd.load_peak % 10u, static_cast<unsigned long long>(gd.transitions),
         static_cast<unsigned long long>(gd.set_failures), static_cast<unsigned long long>(gd.v3d_restores),
         temp / 1000u, (temp % 1000u) / 100u, g_tis_text);
    gd.load_weighted = 0u;
    gd.load_ms = 0u;
    gd.load_peak = 0u;
}

void dvfs_give_up(const char *why) noexcept {
    gd.enabled = false;
    dvfs_set_hz(dvfs_ceiling_hz(), 0u, nullptr, true);
    (void)dvfs_keep_v3d(nullptr);
    dvfs_set_state_text("off (self-test or mailbox failure)");
    klog("[MALUM-DVFS] governor off: %s; ARM back at %u MHz\n", why, gd.cur_hz / 1000000u);
}

void cpu_dvfs_thread(void *) {
    gd.systimer.map(kSysTimerPhys, 0x20u);
    kpi_IOSleep(kDvfsBootHoldMs);

    uint64_t now = dvfs_now_nsec();
    gd.prev_tis_ns = now;
    if (gd.enabled) {
        kpi_IOLockLock(g.policy_lock);
        __atomic_store_n(&g.arm_governed, true, __ATOMIC_RELEASE);
        kpi_IOLockUnlock(g.policy_lock);
        if (!dvfs_self_test()) dvfs_give_up("self-test failed");
    }
    if (gd.enabled) {
        dvfs_set_state_text("ondemand");
        klog("[MALUM-DVFS] governor on: %u levels %u..%u MHz (ceiling %u MHz), sample %u ms, up %u%%, "
             "target %u%%, down factor %u, skip_turbo=%u\n",
             gd.table.count, gd.table.hz[0] / 1000000u, gd.table.hz[gd.table.count - 1u] / 1000000u,
             dvfs_ceiling_hz() / 1000000u, gd.sample_ms, gd.params.up_permille / 10u,
             gd.params.target_permille / 10u, gd.params.down_factor, kDvfsSkipTurbo);
    }

    now = dvfs_now_nsec();
    gd.prev_sample_ns = now;
    for (uint32_t c = 0; c < gd.ncpu; ++c)
        (void)dvfs_read_idle_ticks(c, &gd.prev_idle[c]);
    uint64_t next_publish = 0u;
    uint64_t next_summary = now + kDvfsSummaryMs * 1000000ull;

    for (;;) {
        const uint32_t mult = gd.enabled ? (gd.st.rate_mult ? gd.st.rate_mult : 1u) : 1u;
        uint32_t rem_ms = gd.enabled ? gd.sample_ms * mult : kDvfsPublishMs;
        bool boost_woke = false;
        while (rem_ms > 0u) {
            const uint32_t chunk = rem_ms > kDvfsHoldCheckMs ? kDvfsHoldCheckMs : rem_ms;
            if (gd.enabled && gd.wake_lock) {
                kpi_IOLockLock(gd.wake_lock);
                if (!__atomic_load_n(&gd.boost_wake_pending, __ATOMIC_ACQUIRE)) {
                    uint64_t now_abs = 0u, delta = 0u;
                    kpi_clock_get_uptime(&now_abs);
                    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(chunk) * 1000000ull, &delta);
                    (void)kpi_IOLockSleepDeadline(gd.wake_lock, &gd.boost_wake_pending, now_abs + delta,
                                                  kThreadUnint);
                }
                boost_woke = __atomic_exchange_n(&gd.boost_wake_pending, false, __ATOMIC_ACQ_REL);
                kpi_IOLockUnlock(gd.wake_lock);
            } else {
                kpi_IOSleep(chunk);
            }
            if (boost_woke) break;
            rem_ms -= chunk;
            if (gd.enabled) {
                /* Wake immediately if thermal watchdog (82 C) or SET_CLOCKS lowered the ceiling. */
                const uint32_t ceil = dvfs_ceiling_hz();
                if (ceil != 0u && __atomic_load_n(&gd.cur_hz, __ATOMIC_ACQUIRE) > ceil) break;
            }
        }
        now = dvfs_now_nsec();
        dvfs_account_time(now);

        if (gd.enabled) {
            const uint32_t busiest = dvfs_sample_busiest(now);
            const uint32_t ceil = dvfs_ceiling_hz();
            const uint64_t boost_until = __atomic_load_n(&gd.boost_until_ns, __ATOMIC_ACQUIRE);
            uint32_t next = gd.st.idx;
            if (boost_until != 0u && now < boost_until) {
                next = dv::cap_index(gd.table, ceil);
                gd.st.rate_mult = 1u;
            } else {
                next = dv::evaluate(gd.table, gd.params, gd.st, busiest, ceil);
            }
            if (next != gd.st.idx) {
                dvfs_set_hz(gd.table.hz[next], kDvfsSkipTurbo, nullptr);
                (void)dvfs_keep_v3d(nullptr);
            }
            if (gd.consecutive_failures >= kDvfsMaxFailures) dvfs_give_up("SET_CLOCK_RATE kept failing");
        }
        if (now >= next_publish) {
            dvfs_publish();
            next_publish = now + kDvfsPublishMs * 1000000ull;
        }
        if (now >= next_summary) {
            dvfs_summary();
            next_summary = now + kDvfsSummaryMs * 1000000ull;
        }
    }
}

} // namespace

void cpu_dvfs_start() noexcept {
    uint32_t on = 0u, ms = dv::kDefaultSampleMs, up = dv::kDefaultUpPermille / 10u;
    uint32_t down = dv::kDefaultDownFactor;
    uint32_t boost_ms = kDvfsDefaultBoostMs;
    kpi_PE_parse_boot_argn("malum_dvfs", &on, sizeof(on));
    kpi_PE_parse_boot_argn("malum_dvfs_ms", &ms, sizeof(ms));
    kpi_PE_parse_boot_argn("malum_dvfs_up", &up, sizeof(up));
    kpi_PE_parse_boot_argn("malum_dvfs_down", &down, sizeof(down));
    kpi_PE_parse_boot_argn("malum_dvfs_boost_ms", &boost_ms, sizeof(boost_ms));
    if (boost_ms > 2000u) boost_ms = 2000u;
    if (ms < 20u) ms = 20u;
    if (ms > 1000u) ms = 1000u;
    if (up < 10u) up = 10u;
    if (up > 95u) up = 95u;
    if (down < 1u) down = 1u;
    if (down > 100u) down = 100u;

    gd.sample_ms = ms;
    gd.params = dv::make_params(up * 10u, down);
    dv::build_table(g.clocks.arm.low, g.clocks.arm.high, gd.table);
    gd.st = dv::State{0u, 1u};
    uint32_t cur = 0u;
    get_clock_rate(kClkArm, &cur);
    gd.cur_hz = cur;
    gd.st.idx = dv::index_of_rate(gd.table, cur);
    const int hz = kpi_hz;
    gd.tick_ns = (hz > 0 && hz <= 10000) ? 1000000000ull / static_cast<uint64_t>(hz) : 0u;
    const int n = kpi_ml_get_cpu_count();
    gd.ncpu =
        (n <= 0) ? 1u : (static_cast<uint32_t>(n) > kDvfsMaxCpus ? kDvfsMaxCpus : static_cast<uint32_t>(n));

    uint32_t report_on = 1u;
    kpi_PE_parse_boot_argn("malum_cpu_report", &report_on, sizeof(report_on));
    if (report_on != 0u && gd.table.count >= 2u && cur != 0u) {
        if (cpu_report::start(gd.table, cur)) {
            klog("[MALUM-CLOCK] CPU operating-point reporting active (%u levels, %u..%u MHz, cur=%u MHz)\n",
                 gd.table.count, gd.table.hz[0] / 1000000u, gd.table.hz[gd.table.count - 1u] / 1000000u,
                 cur / 1000000u);
        } else {
            klog("[MALUM-CLOCK] CPU residency reporting unavailable\n");
        }
    } else if (report_on == 0u) {
        klog("[MALUM-CLOCK] CPU operating-point reporting disabled (malum_cpu_report=0)\n");
    }

    if (!on) {
        gd.enabled = false;
        dvfs_set_state_text("off (malum_dvfs=0)");
        return;
    }

    const char *why = nullptr;
    if (gd.table.count < 2u)
        why = "firmware reported no ARM clock range";
    else if (gd.tick_ns == 0u)
        why = "kernel hz unavailable";
    else if (dv::cap_index(gd.table, dvfs_ceiling_hz()) == 0u)
        why = "configured ARM target leaves only one level";
    gd.boost_ms = boost_ms;
    gd.boost_until_ns = 0u;
    gd.boost_wake_pending = false;
    if (why == nullptr) gd.wake_lock = kpi_IOLockAlloc();
    __atomic_store_n(&gd.enabled, why == nullptr, __ATOMIC_RELEASE);
    dvfs_set_state_text(gd.enabled ? "starting (boot clock for 60 s)" : "off");
    klog("[MALUM-DVFS] ARM %u..%u MHz (target %u MHz), %u CPUs, hz=%d: governor %s%s%s\n",
         g.clocks.arm.low / 1000000u, g.clocks.arm.high / 1000000u, dvfs_ceiling_hz() / 1000000u, gd.ncpu, hz,
         gd.enabled ? "starts after the 60 s boot hold" : "off", why ? " - " : "", why ? why : "");
    if (gd.enabled) kpi_IOCreateThread(cpu_dvfs_thread, nullptr);
}

void notify_hid_input() noexcept {
    if (!__atomic_load_n(&gd.enabled, __ATOMIC_ACQUIRE)) return;
    const uint32_t boost_ms = gd.boost_ms;
    if (boost_ms == 0u || !gd.wake_lock) return;
    const uint64_t until = dvfs_now_nsec() + static_cast<uint64_t>(boost_ms) * 1000000ull;
    __atomic_store_n(&gd.boost_until_ns, until, __ATOMIC_RELEASE);
    const uint32_t ceil = dvfs_ceiling_hz();
    if (ceil != 0u && __atomic_load_n(&gd.cur_hz, __ATOMIC_ACQUIRE) < ceil) {
        if (!__atomic_exchange_n(&gd.boost_wake_pending, true, __ATOMIC_ACQ_REL)) {
            kpi_IOLockLock(gd.wake_lock);
            kpi_IOLockWakeup(gd.wake_lock, &gd.boost_wake_pending, true);
            kpi_IOLockUnlock(gd.wake_lock);
        }
    }
}

void query_telemetry_cached(Telemetry &out) noexcept {
    mem_zero(&out, sizeof(out));
    out.board_rev = g.board_rev;
    out.arm_max_hz = g.clocks.arm.high;
    out.v3d_max_hz = g.clocks.v3d.high;
    if (!g.ready) return;
    const uint32_t dvfs_hz = __atomic_load_n(&gd.cur_hz, __ATOMIC_ACQUIRE);
    const uint32_t arm_hz = dvfs_hz != 0u ? dvfs_hz : arm_target_hz();
    const uint32_t v3d_hz = v3d_target_hz();
    out.arm_cur_hz = arm_hz;
    out.arm_meas_hz = arm_hz;
    out.v3d_cur_hz = v3d_hz;
    out.v3d_meas_hz = v3d_hz;
    out.temp_millic = __atomic_load_n(&g.last_temp_millic, __ATOMIC_ACQUIRE);
    out.throttled = __atomic_load_n(&g.throttle.raw, __ATOMIC_ACQUIRE);
}

} // namespace malum::mbox
