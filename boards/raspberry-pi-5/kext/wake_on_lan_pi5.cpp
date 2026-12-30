/* Leaves the note for stage 1's Wake on LAN listener (see wake_on_lan_pi5.hpp). */

#include "wake_on_lan_pi5.hpp"
#include "../boot/wol_packet.h"
#include "boot_device.hpp"
#include "eth_rp1_macb.hpp"
#include "vma2_kpi.hpp"

namespace malum::wol {

namespace {

constexpr uint64_t kPsciSystemReset = 0x84000009ull;
constexpr const char kFeature[] = "WakeOnMagicPacket";
constexpr uint32_t kOnAnyPower = 7u;      /* AC, battery, UPS */
constexpr unsigned long kWakeOnLan = 4ul; /* kPMEthernetWakeOnLANSettings */

using GetAggressivenessFn = IOReturn (*)(IOService *self, unsigned long type, unsigned long *value);

MmioRegion g_notes[2];
uint8_t g_mac[6];
bool g_ready = false;

volatile uint32_t *words(const MmioRegion &note) noexcept {
    return reinterpret_cast<volatile uint32_t *>(note.raw());
}

} // namespace

void prepare() noexcept {
    if (!wanted(kpi_PE_boot_args(), bootdev::firmware_cmdline())) return;
    if (!eth::board_mac(g_mac) || !wol_mac_ok(g_mac)) {
        klog("[malum:wol] off: this Pi's Ethernet address isn't known\n");
        return;
    }
    if (!g_notes[0].map(WOL_NOTE_PA, WOL_NOTE_WORDS * 4u) ||
        !g_notes[1].map(WOL_NOTE_COPY_PA, WOL_NOTE_WORDS * 4u)) {
        klog("[malum:wol] off: no mapping for the note\n");
        return;
    }
    g_ready = true;
    /* Without a driver that can do it, powerd reports the switch as off. */
    if (IOService *root = kpi_IOService_getPMRootDomain())
        kpi_IOPMrootDomain_publishFeature(root, kFeature, kOnAnyPower, nullptr);
    klog("[malum:wol] on: after a shutdown the Pi listens for a magic packet\n");
}

void look_at_switch() noexcept {
    IOService *root = g_ready ? kpi_IOService_getPMRootDomain() : nullptr;
    if (!root) return;
    unsigned long value = 0;
    auto *vt = *reinterpret_cast<uint64_t **>(root);
    const IOReturn result =
        reinterpret_cast<GetAggressivenessFn>(vt[kpi::kSlotGetAggressiveness])(root, kWakeOnLan, &value);
    if (switched_off(result, value)) {
        g_ready = false;
        klog("[malum:wol] \"Wake for network access\" is off: turning the Pi off\n");
    } else {
        klog("[malum:wol] \"Wake for network access\": %lu (0x%x)\n", value, static_cast<uint32_t>(result));
    }
}

void before_power_off() noexcept {
    if (!g_ready) return;
    klog("[malum:wol] restarting to listen for a magic packet\n");
    for (const MmioRegion &note : g_notes)
        wol_note_write(words(note), g_mac);
    register uint64_t x0 __asm__("x0") = kPsciSystemReset;
    __asm__ volatile("dsb sy\nhvc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
    for (const MmioRegion &note : g_notes)
        wol_note_erase(words(note));
    klog("[malum:wol] the firmware didn't restart the Pi, turning it off\n");
}

} // namespace malum::wol
