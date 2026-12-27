/* bcm2712-rpi-5-b.dts: ACT is gio_aon 9, active-low with the mmc0 trigger.
 * Leave the separate RP1 power LED alone. */
#include "led_bcm2712.hpp"
#include "radio_pins.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::led {

uint32_t io_active = 0;

namespace {

/* bcm2712.dtsi soc ranges + bcm2712-ds.dtsi pinctrl_aon.
 * drivers/pinctrl/bcm/pinctrl-bcm2712.c: AGPIO_REGS(9, 4, 1/0, ...), GPIO fsel 0. */
constexpr uint64_t kPinctrl = 0x107d510700ULL, kGio = 0x107d517c00ULL;
constexpr uint32_t kMux = 4u * 4u;
/* drivers/gpio/gpio-brcmstb.c: bank 0, 32-bit DATA and IODIR (0 = output). */
constexpr uint32_t kData = 0x04u, kDir = 0x08u;
MmioRegion gio;
bool idle_high;
uint32_t pulse_count;

/* SDHCI switches the card's supply and 1.8 V rail in the same register whenever
 * a card comes or goes, from its own thread. */
void drive(bool dark) noexcept {
    (void)radio::update_pins(gio, kData, kAct, level(0u, idle_high != dark));
}

void poll(void *) noexcept {
    Pulse pulse{};
    uint32_t epochs = 0u;
    for (;;) {
        kpi_IOSleep(32u);
        if (__atomic_exchange_n(&io_active, 0u, __ATOMIC_RELAXED) != 0u) ++epochs;
        if (!pulse.step(epochs)) continue;
        drive(pulse.dark);
        if (!pulse.dark) {
            __atomic_store_n(&pulse_count, pulse.count, __ATOMIC_RELAXED);
            if (pulse.count == 1u || (pulse.count % 512u) == 0u)
                klog("[MALUM-LED] pulses=%u epochs=%u data=0x%x\n", pulse.count, pulse.seen, gio.rd32(kData));
        }
    }
}

} // namespace

uint32_t pulses() noexcept {
    return __atomic_load_n(&pulse_count, __ATOMIC_RELAXED);
}

bool init() noexcept {
    const uint32_t rev = mbox::board_revision();
    if (!is_pi5(rev)) {
        klog("[MALUM-LED] unknown board 0x%x, leaving ACT alone\n", rev);
        return false;
    }
    char arg[16]{};
    const bool have_arg = kpi_PE_parse_boot_argn("malum_led", arg, sizeof(arg) - 1);
    Mode selected = mode(have_arg ? arg : nullptr);
    if (selected == Mode::Invalid) {
        klog("[MALUM-LED] unknown malum_led, using activity\n");
        selected = Mode::Activity;
    }
    MmioRegion pinctrl;
    if (!pinctrl.map(kPinctrl, 0x20u) || !gio.map(kGio, 0x40u)) {
        klog("[MALUM-LED] AON map failed\n");
        return false;
    }
    const uint32_t shift = mux_shift(rev);
    const uint32_t mux = (pinctrl.rd32(kMux) >> shift) & 15u;
    const uint32_t dir = gio.rd32(kDir), data = gio.rd32(kData);
    /* Treat the firmware's running level as lit. Don't steal an alternate
     * function or guess polarity if firmware didn't leave a driven GPIO. */
    if (mux || (dir & kAct)) {
        klog("[MALUM-LED] leaving AON GPIO9 alone (mux=%u dir=0x%x)\n", mux, dir);
        return false;
    }
    idle_high = (data & kAct) != 0;
    klog("[MALUM-LED] AON GPIO9 rev=0x%x mux=0 shift=%u output idle=%u data=0x%x mode=%s pulses=0\n", rev,
         shift, idle_high, data, selected == Mode::Activity ? "activity" : arg);
    if (selected == Mode::Off) drive(true);
    if (selected == Mode::Activity && !kpi_IOCreateThread(poll, nullptr)) {
        klog("[MALUM-LED] poll thread failed, leaving ACT steady\n");
        return false;
    }
    return true;
}

} // namespace malum::led
