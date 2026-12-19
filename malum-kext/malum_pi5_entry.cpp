/* Clean-room Raspberry Pi 5 (BCM2712) hardware bundle entry point for macOS 27.2.1 (vma2).
 *
 * Hooked at bsd_init's call to _IOFindBSDRoot:
 *   - No-op on non-Pi5 platforms (QEMU/virtual): requires explicit boot-arg `ravyn_pi5=1`.
 *   - On Raspberry Pi 5:
 *       1. VideoCore Property Mailbox (clocks, thermal watchdog, board rev)
 *       2. BCM2712 SDHCI v3.0 microSD block storage (`RavynPi5SDHCI` -> disk0/APFS)
 *       3. Broadcom VideoCore VII V3D 7.1.7 GPU + MMU + TFU/CSD self-tests +
 *          `RavynV3DAccelerator` / `IOAccelV3DUserClient`
 *   - Proceeds straight into _IOFindBSDRoot() so APFS mounts the root volume cleanly!
 */

#include "apple_usb.hpp"
#include "bluetooth_cyw43455.hpp"
#include "boot_device.hpp"
#include "display_bcm2712.hpp"
#include "eth_rp1_macb.hpp"
#include "freeze_probe.hpp"
#include "wifi_bcm43455.hpp"
#include "wifi_native.hpp"
#include "xhci_rp1.hpp"
#include "malum_v3d_service.hpp"
#include "nvme_bcm2712.hpp"
#include "header_rp1.hpp"
#include "pcie2_diag_log.hpp"
#include "pwrbtn_bcm2712.hpp"
#include "rtc_bcm2712.hpp"
#include "sdhci_bcm2712.hpp"
#include "shutdown_pi5.hpp"
#include "smc_pi5.hpp"
#include "status_bcm2712.hpp"
#include "sysinfo_pi5.hpp"
#include "trap_census.hpp"
#include "usb_storage_rp1.hpp"
#include "v3d71_hw.hpp"
#include "vc_mailbox.hpp"
#include "led_bcm2712.hpp"
#include "vma2_kpi.hpp"

/* -mstrict-align (build_malum_kext.py) makes clang call these for struct copies and initializers it
 * cannot prove aligned. Volatile byte access keeps clang from turning the loops back into calls. */
extern "C" void *memcpy(void *dst, const void *src, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    const auto *s = static_cast<const volatile uint8_t *>(src);
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dst;
}

extern "C" void *memset(void *dst, int c, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i)
        d[i] = static_cast<uint8_t>(c);
    return dst;
}

/* Darwin ARM64 variadic ABI trampoline:
 *   x0 = fmt, x1 = const uint64_t *args, x2 = count
 * Places args[0..count-1] sequentially at [sp + 0..], 16-byte aligned, then calls kpi_IOLog. */
__asm__(".text\n"
        ".balign 4\n"
        ".global ravyn_darwin_iolog_tramp\n"
        "ravyn_darwin_iolog_tramp:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x29, sp\n"
        "  cbz x2, 2f\n"
        "  lsl x3, x2, #3\n"
        "  add x3, x3, #15\n"
        "  and x3, x3, #~15\n"
        "  sub sp, sp, x3\n"
        "  mov x4, #0\n"
        "1:\n"
        "  ldr x5, [x1, x4, lsl #3]\n"
        "  str x5, [sp, x4, lsl #3]\n"
        "  add x4, x4, #1\n"
        "  cmp x4, x2\n"
        "  b.lo 1b\n"
        "2:\n"
        "  bl kpi_IOLog\n"
        "  mov sp, x29\n"
        "  ldp x29, x30, [sp], #16\n"
        "  ret\n");

/* The platform device already exists at bsd_init. Replace only the public
 * OSString. The device tree and the platform UUID keep their original values. */
static void publish_board_serial() noexcept {
    char serial[17];
    if (!ravyn::mbox::get_board_serial(serial)) {
        ravyn::klog("[RAVYN-ID] board serial unavailable\n");
        return;
    }
    auto *match = kpi_IOService_serviceMatching("IOPlatformExpertDevice", nullptr);
    auto *dev = match ? kpi_IOService_copyMatchingService(match) : nullptr;
    if (match) kpi_OSObject_release(reinterpret_cast<ravyn::OSObject *>(match));
    const bool ok = dev && kpi_IORegistryEntry_setPropStr(dev, "IOPlatformSerialNumber", serial);
    if (dev) kpi_OSObject_release(reinterpret_cast<ravyn::OSObject *>(dev));
    ravyn::klog("[RAVYN-ID] Pi serial=%s IOPlatformSerialNumber=%s\n", serial, ok ? "published" : "failed");
}

extern "C" int ravyn_pi5_before_find_bsd_root(char *rootName, unsigned int rootNameSize, uint32_t *rootDev,
                                              uint32_t *flags) {
    static bool s_initialized = false;
    static bool s_pi5_active = false;
    if (!s_initialized) {
        s_initialized = true;
        int is_pi5 = 0;
        if (kpi_PE_parse_boot_argn("ravyn_pi5", &is_pi5, sizeof(is_pi5)) && is_pi5 == 1) {
            s_pi5_active = true;
            auto elapsed_ms = [](uint64_t t0) noexcept -> uint32_t {
                return static_cast<uint32_t>((ravyn::now_usec() - t0) / 1000ULL);
            };
            const uint64_t t_boot = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] macOS 27.2.1 BCM2712 native driver suite starting...\n");
            ravyn::bootdev::init();
            ravyn::status::Stages stages{};

            uint64_t t0 = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] Stage 1: VideoCore Property Mailbox...\n");
            stages.mailbox = ravyn::mbox::init();
            if (stages.mailbox) {
                publish_board_serial();
                ravyn::sysinfo::publish();
            }
            const uint32_t ms_mbox = elapsed_ms(t0);

            t0 = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] Stage 1b: DA9091 PMIC Hardware RTC (IORTC)...\n");
            stages.rtc = ravyn::rtc::register_rtc();
            const uint32_t ms_rtc = elapsed_ms(t0);

            t0 = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] Stage 2: BCM2712 SDHCI microSD...\n");
            stages.sd = ravyn::sdhci::register_service();
            stages.led = ravyn::led::init();
            const uint32_t ms_sd = elapsed_ms(t0);

            t0 = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] Stage 2b: BCM2712 PCIe1 NVMe 1.4+...\n");
            stages.nvme = ravyn::nvme::register_nvme();
            const uint32_t ms_nvme = elapsed_ms(t0);

            t0 = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] Stage 3: Broadcom VideoCore VII V3D 7.1.7...\n");
            stages.v3d = ravyn::v3d::init();
            if (stages.v3d) stages.accelerator = ravyn::v3d_svc::register_service();
            const uint32_t ms_v3d = elapsed_ms(t0);

            t0 = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] Stage 4: BCM2712 HDMI Display (IOBootFramebuffer)...\n");
            ravyn::eth::register_timesync_ethernet_stub();
            stages.display = ravyn::display::register_display();
            const uint32_t ms_disp = elapsed_ms(t0);

            /* Read-only PCIe2 (RP1 link) state as firmware left it, before the RP1 drivers start. */
            ravyn::pcie2diag::log_state("before RP1 drivers");

            t0 = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] Stage 5: RP1 Cadence GEM Gigabit Ethernet (en0)...\n");
            stages.ethernet = ravyn::eth::register_ethernet();
            const uint32_t ms_eth = elapsed_ms(t0);

            t0 = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] Stage 5b: Pi 5 fan (RP1 PWM1)...\n");
            stages.fan = ravyn::fan::init();
            const uint32_t ms_fan = elapsed_ms(t0);

            t0 = ravyn::now_usec();
            stages.apple_usb = ravyn::apple_usb::selected();
            if (stages.apple_usb) {
                ravyn::klog("[RAVYN-PI5] Stage 6: RP1 USB left to AppleUSBXHCIPCI (malum_usb=apple*)\n");
            } else {
                ravyn::klog("[RAVYN-PI5] Stage 6: RP1 USB 3.0 xHCI Host & Native HID...\n");
                stages.usb = ravyn::xhci::register_usb();
            }
            const uint32_t ms_usb = elapsed_ms(t0);

            t0 = ravyn::now_usec();
            if (ravyn::wifi_native::selected()) {
                ravyn::klog(
                    "[RAVYN-PI5] Stage 7: BCM2712 SDIO2 + CYW43455 Native Wi-Fi (malum_wifi=native)...\n");
                stages.wifi = ravyn::wifi_native::register_wifi();
            } else {
                ravyn::klog("[RAVYN-PI5] Stage 7: BCM2712 SDIO2 + CYW43455 Wi-Fi (en1)...\n");
                stages.wifi = ravyn::wifi::register_wifi();
            }
            const uint32_t ms_wifi = elapsed_ms(t0);

            if (ravyn::bt::enabled()) {
                ravyn::klog("[RAVYN-PI5] Stage 7b: BCM2712 CYW43455 Bluetooth H4 UART (malum_bt=1)...\n");
                stages.bluetooth = ravyn::bt::register_bluetooth();
            }

            t0 = ravyn::now_usec();
            ravyn::klog("[RAVYN-PI5] Stage 8: Pi 5 power button (HID Consumer Power)...\n");
            stages.power_button = ravyn::pwrbtn::register_power_button();
            const uint32_t ms_pwr = elapsed_ms(t0);

            ravyn::klog("[RAVYN-PI5] Stage 8b: AppleSMC + HID thermal sensors...\n");
            stages.smc = ravyn::smc::start();
            ravyn::klog("[RAVYN-PI5] Stage 8c: RP1 40-pin header (GPIO/I2C/SPI/UART)...\n");
            stages.header = ravyn::header::start();
            /* HDMI audio was removed until a clean-room version lands; the boot-arg is a no-op. */
            int hdmi_audio_arg = 0;
            if (kpi_PE_parse_boot_argn("malum_hdmi_audio", &hdmi_audio_arg, sizeof(hdmi_audio_arg)) &&
                hdmi_audio_arg == 1) {
                ravyn::klog("[RAVYN-AUDIO] HDMI audio is not built in this version\n");
            }
            /* Same registers again: anything latched during RP1 bring-up shows up here. */
            ravyn::pcie2diag::log_state("after RP1 drivers");
            /* Last, so every driver it quiesces at halt/restart already exists. */
            ravyn::shutdown::register_quiesce();
            /* Opt-in (malum_hb=1): read-only GIC/timer heartbeat thread for silent freezes. */
            (void)ravyn::freeze_probe::start();
            /* Before the root mounts, so the flags are fixed before cc_fips_test or any user code runs. */
            (void)ravyn::trap_census::configure_shim();
            /* Opt-in (malum_trapstat=1): count the instructions the EL1 shim rewrites or emulates. */
            (void)ravyn::trap_census::start();

            stages.boot_init_ms = elapsed_ms(t_boot);
            if (!ravyn::status::publish(stages)) ravyn::klog("[RAVYN-STATUS] publish failed\n");
            ravyn::klog("[RAVYN-PI5] Boot timings (ms): total=%u mbox=%u rtc=%u sd=%u nvme=%u v3d=%u "
                        "disp=%u eth=%u fan=%u usb=%u wifi=%u pwr=%u\n",
                        stages.boot_init_ms, ms_mbox, ms_rtc, ms_sd, ms_nvme, ms_v3d, ms_disp, ms_eth, ms_fan,
                        ms_usb, ms_wifi, ms_pwr);
            ravyn::klog("[RAVYN-PI5] BCM2712 hardware bring-up complete -> entering IOFindBSDRoot\n");
        }
    }
    const int status = kpi_IOFindBSDRoot(rootName, rootNameSize, rootDev, flags);
    if (s_pi5_active) {
        if (rootName && rootNameSize) {
            const uint64_t root_id = ravyn::bootdev::root_resolved(rootName);
            if (status == 0) ravyn::bootdev::publish_boot_uuid(root_id);
        }
        ravyn::usb_stor::root_device_resolved();
        ravyn::sdhci::root_device_resolved();
        ravyn::nvme::root_device_resolved();
    }
    return status;
}
