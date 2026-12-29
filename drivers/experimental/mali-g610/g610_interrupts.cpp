// SPDX-License-Identifier: MIT
#include "g610_device.hpp"

namespace malum::g610 {

static void on_irq(OSObject *, void *context, IOService *, int index) {
    auto &device = *static_cast<Device *>(context);
    if (interrupt(device.regs, index)) {
        __atomic_fetch_or(&device.pending, 1u << index, __ATOMIC_RELEASE);
        device.events.signal();
    }
}

bool Device::disconnect() noexcept {
    if (!nub) return true;
    mask_all(regs);
    while (enabled) {
        if (kpi_IOService_disableInterrupt(nub, enabled - 1)) return false;
        --enabled;
    }
    while (registered) {
        if (kpi_IOService_unregisterInterrupt(nub, registered - 1)) return false;
        --registered;
    }
    kpi_OSObject_release(reinterpret_cast<OSObject *>(nub));
    nub = nullptr;
    take_events();
    return true;
}

bool Device::connect() noexcept {
    if (nub || !regs.valid() || !features.id || !events.enable()) return false;
    auto *entry = reinterpret_cast<OSObject *>(kpi_IOBSDRegistryEntryForDeviceTree("/arm-io/mali"));
    if (!entry) return false;
    auto *service = kpi_OSMetaClassBase_metaCast(entry, "IOService");
    if (!service) {
        kpi_OSObject_release(entry);
        return false;
    }
    // Hold the DT lookup reference through the last successful unregister.
    nub = reinterpret_cast<IOService *>(const_cast<OSObject *>(service));
    mask_all(regs);
    for (; registered < 3; ++registered)
        if (kpi_IOService_registerInterrupt(nub, registered, entry, on_irq, this)) break;
    if (registered == 3) {
        for (; enabled < 3; ++enabled)
            if (kpi_IOService_enableInterrupt(nub, enabled)) break;
    }
    if (enabled != 3) {
        if (!disconnect()) klog("[MALI] IRQ cleanup failed, retaining nub\n");
        return false;
    }
    acknowledge(regs, gpu, 0, faults | clean_done);
    return true;
}

} // namespace malum::g610
