/* One named IOService under IOResources. It needs no custom methods or user client. */
#include "status_bcm2712.hpp"
#include "eth_rp1_macb.hpp"
#include "led_bcm2712.hpp"
#include "nvme_bcm2712.hpp"
#include "pmic_rails.hpp"
#include "sdhci_bcm2712.hpp"
#include "vma2_kpi.hpp"

namespace malum::status {

namespace {

IOService *g_service = nullptr;

/* Only the watchdog writes these. Retry a failed property allocation next poll.
 * Use 64-bit OSNumbers because ioreg sign-extends 32-bit clocks above INT32_MAX. */
struct Property {
    const char *key;
    board::Reading last{};
    void set(IOService *svc, uint32_t value) noexcept {
        if (last.changed(value) && kpi_IORegistryEntry_setPropU64(svc, key, value, 64u)) last = {value, true};
    }
};

struct Property64 {
    const char *key;
    uint64_t last = 0u;
    bool valid = false;
    void set(IOService *svc, uint64_t value) noexcept {
        if ((!valid || value != last) && kpi_IORegistryEntry_setPropU64(svc, key, value, 64u)) {
            last = value;
            valid = true;
        }
    }
};

struct Clock {
    Property rate, measured, target;
    bool sample(IOService *svc, uint32_t id, uint32_t target_hz) noexcept {
        target.set(svc, target_hz);
        uint32_t hz;
        const bool ok = mbox::get_clock_rate(id, &hz);
        if (ok) rate.set(svc, hz);
        const bool measured_ok = mbox::get_clock_measured(id, &hz);
        if (measured_ok) measured.set(svc, hz);
        return ok && measured_ok;
    }
};

} // namespace

bool publish(const Stages &s) noexcept {
    auto *provider = kpi_IOService_getResourceService();
    if (!provider) return false;
    auto *svc = kpi_IOService_alloc(&kpi_gMetaClass_IOService);
    if (!svc) return false;
    if (!kpi_IOService_init(svc, nullptr)) {
        kpi_OSObject_release(reinterpret_cast<OSObject *>(svc));
        return false;
    }
    kpi_IORegistryEntry_setName(svc, "MalumPi5Status", nullptr);
    auto put = [svc](const char *key, uint32_t value) {
        if (!kpi_IORegistryEntry_setPropU64(svc, key, value, 64u))
            klog("[MALUM-STATUS] could not publish %s\n", key);
    };
    put("Mailbox", s.mailbox);
    put("RTC", s.rtc);
    put("SD", s.sd);
    put("LED", s.led);
    put("NVMe", s.nvme);
    put("V3D", s.v3d);
    put("Accelerator", s.accelerator);
    put("Display", s.display);
    put("Ethernet", s.ethernet);
    put("Fan", s.fan);
    put("AppleUSBSelected", s.apple_usb);
    if (!s.apple_usb) put("USB", s.usb);
    put("WiFi", s.wifi);
    put("Bluetooth", s.bluetooth);
    put("PowerButton", s.power_button);
    put("SMC", s.smc);
    put("Header", s.header);
    put("HDMIAudio", s.hdmi_audio);
    put("BootInitMs", s.boot_init_ms);
    uint32_t fw;
    if (mbox::firmware_revision(fw)) put("FirmwareRevision", fw);
    if (mbox::board_revision()) put("BoardRevision", mbox::board_revision());

    if (!kpi_IOService_attach(svc, provider)) {
        kpi_OSObject_release(reinterpret_cast<OSObject *>(svc));
        return false;
    }
    kpi_IOService_registerService(svc, 0u);
    /* Keep the allocation reference for the lifetime of the watchdog. */
    __atomic_store_n(&g_service, svc, __ATOMIC_RELEASE);
    return true;
}

void update(bool temp_ok, uint32_t millic, bool throttle_ok, const board::Throttle &throttle, bool thermal,
            const fan::Sample &fan) noexcept {
    auto *svc = __atomic_load_n(&g_service, __ATOMIC_ACQUIRE);
    if (!svc) return;

    static Property temp{"DieTemperatureMilliC"}, temp_valid{"TemperatureValid"};
    static Property duty{"FanDuty"}, rpm{"FanRPM"}, stalled{"FanStalled"};
    static Property raw{"ThrottleFlags"}, sticky{"ThrottleStickyFlags"}, valid{"ThrottleValid"};
    static Property safe{"ThermalThrottled"}, clocks_valid{"ClocksValid"};
    static Clock arm{{"ArmClockHz"}, {"ArmMeasuredHz"}, {"ArmTargetHz"}};
    static Clock v3d{{"V3dClockHz"}, {"V3dMeasuredHz"}, {"V3dTargetHz"}};

    static Property pulses{"LedPulses"};
    pulses.set(svc, led::pulses());
    static Property sd_irq{"SdInterruptDriven"};
    static Property64 sd_sleeps{"SdSleeps"}, sd_spun{"SdWaitsPolled"};
    const WaitStats sd = sdhci::wait_stats();
    sd_irq.set(svc, sd.interrupts);
    sd_sleeps.set(svc, sd.sleeps);
    sd_spun.set(svc, sd.spun);
    if (nvme::is_online()) {
        static Property nvme_irq{"NvmeInterruptDriven"};
        static Property64 nvme_sleeps{"NvmeSleeps"}, nvme_spun{"NvmeWaitsPolled"};
        const WaitStats drive = nvme::wait_stats();
        nvme_irq.set(svc, drive.interrupts);
        nvme_sleeps.set(svc, drive.sleeps);
        nvme_spun.set(svc, drive.spun);
        static Property64 nvme_tail_reqs{"NvmeTailSplitReqs"}, nvme_tail_chunks{"NvmeTailSplitChunks"},
            nvme_tail_fg{"NvmeTailFgSignals"}, nvme_tail_throt{"NvmeTailBgThrottled"},
            nvme_tail_promo{"NvmeTailBgPromoted"};
        const nvme::TailStats ts = nvme::tail_stats();
        nvme_tail_reqs.set(svc, ts.split_reqs);
        nvme_tail_chunks.set(svc, ts.split_chunks);
        nvme_tail_fg.set(svc, ts.fg_read_signals);
        nvme_tail_throt.set(svc, ts.bg_throttled);
        nvme_tail_promo.set(svc, ts.bg_promoted);
    }
    if (temp_ok) temp.set(svc, millic);
    temp_valid.set(svc, temp_ok);
    if (fan.ready) {
        duty.set(svc, fan.duty);
        rpm.set(svc, fan.rpm);
        stalled.set(svc, fan.stalled);
    }
    if (throttle_ok) {
        raw.set(svc, throttle.raw);
        sticky.set(svc, throttle.sticky);
    }
    valid.set(svc, throttle_ok);
    safe.set(svc, thermal);
    const bool arm_ok = arm.sample(svc, mbox::kClkArm, mbox::arm_target_hz());
    const bool v3d_ok = v3d.sample(svc, mbox::kClkV3d, mbox::v3d_target_hz());
    clocks_valid.set(svc, arm_ok && v3d_ok);

    if (eth::is_online()) {
        const eth_tx::Counters tx = eth::get_tx_counters();
        static Property64 eth_tx_ok{"EthTxPackets"};
        static Property64 eth_tx_drops{"EthTxDrops"};
        static Property64 eth_tx_drop_ring{"EthTxDropRingFull"};
        static Property64 eth_tx_drop_lin{"EthTxDropLinBusy"};
        static Property64 eth_tx_drop_len{"EthTxDropBadLen"};
        static Property64 eth_tx_drop_zero{"EthTxDropZeroSegs"};
        static Property64 eth_tx_wait_ok{"EthTxWaitOk"};
        static Property64 eth_tx_linear{"EthTxLinear"};
        static Property64 eth_tx_hw_err{"EthTxHwErrors"};
        static Property eth_tx_hwm{"EthTxRingHighWater"};
        static Property64 eth_tx_restarts{"EthTxRestarts"};
        eth_tx_restarts.set(svc, tx.tx_restarts);
        eth_tx_ok.set(svc, tx.submit_ok);
        eth_tx_drops.set(svc, tx.total_drops());
        eth_tx_drop_ring.set(svc, tx.drop_ring_full);
        eth_tx_drop_lin.set(svc, tx.drop_lin_busy);
        eth_tx_drop_len.set(svc, tx.drop_bad_len);
        eth_tx_drop_zero.set(svc, tx.drop_zero_segs);
        eth_tx_wait_ok.set(svc, tx.submit_wait_ok);
        eth_tx_linear.set(svc, tx.submit_linear);
        eth_tx_hw_err.set(svc, tx.total_hw_errors());
        eth_tx_hwm.set(svc, tx.ring_high_water);
    }
}

/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
bool update_pmic(const char *pmic_text) noexcept {
    auto *svc = __atomic_load_n(&g_service, __ATOMIC_ACQUIRE);
    if (!svc) return false;

    const auto core = pmic::read(pmic_text, "VDD_CORE");
    if (core.paired()) {
        kpi_IORegistryEntry_setPropU64(svc, "CoreRailMicrovolts", core.uv, 64u);
        kpi_IORegistryEntry_setPropU64(svc, "CoreRailMicroamps", core.ua, 64u);
    }
    kpi_IORegistryEntry_setPropBool(svc, "CoreRailValid", core.paired());

    auto *sample = kpi_OSDictionary_withCapacity(sizeof(pmic::rails) / sizeof(pmic::rails[0]));
    if (!sample) return true;
    auto put_u64 = [](OSObject *dict, const char *key, uint64_t val) {
        if (auto *num = kpi_OSNumber_withNumber(val, 64u)) {
            kpi_OSDictionary_setObject(dict, key, num);
            kpi_OSObject_release(num);
        }
    };
    for (const auto *name : pmic::rails) {
        const auto r = pmic::read(pmic_text, name);
        if (!r.voltage && !r.current) continue;
        auto *rail = kpi_OSDictionary_withCapacity(3u);
        if (!rail) continue;
        if (r.voltage) put_u64(rail, "Microvolts", r.uv);
        if (r.current) put_u64(rail, "Microamps", r.ua);
        if (r.paired()) put_u64(rail, "Microwatts", r.microwatts());
        kpi_OSDictionary_setObject(sample, name, rail);
        kpi_OSObject_release(rail);
    }
    kpi_IORegistryEntry_setPropObj(svc, "PowerRails", sample);
    kpi_OSObject_release(sample);
    return true;
}

bool set_object(const char *key, OSObject *value) noexcept {
    auto *svc = __atomic_load_n(&g_service, __ATOMIC_ACQUIRE);
    return svc && kpi_IORegistryEntry_setPropObj(svc, key, value);
}

} // namespace malum::status
