// SPDX-License-Identifier: MIT
#include "rk3588_gpu_power.hpp"
#include "g610_device.hpp"

namespace malum::rk3588 {

// Like the PMU and RTC mappings these Device mappings live for the whole boot.
// Recovery uses the GPU command interface, never a second SoC power transition.
g610::Device *probe_gpu() noexcept {
    using namespace rk3588_power;
    static g610::Device device;
    static MmioRegion cru, pmu;
    if (device.regs.valid()) return nullptr;
    if (!device.reserve()) {
        klog("[MALI] missing or invalid firmware reservation\n");
        return nullptr;
    }
    if ((!cru.valid() && !cru.map(kCruPhys, 0x1000)) || (!pmu.valid() && !pmu.map(kPmuPhys, 0x9000)) ||
        !device.regs.map(kGpuPhys, 0x1000000)) {
        klog("[MALI] MMIO map failed\n");
        return nullptr;
    }
    const auto power = start_gpu(cru, pmu, kpi_IODelay);
    if (power != GpuPower::Ready) {
        klog("[MALI] power stage %u failed\n", unsigned(power));
        return nullptr;
    }
    const auto result = g610::start(device.regs, device.features, kpi_IODelay);
    if (result != g610::Start::Ready) {
        klog("[MALI] GPU stage %u failed, id=%x\n", unsigned(result), device.regs.rd32(0));
        return nullptr;
    }
    if (!device.connect()) {
        klog("[MALI] interrupt setup failed\n");
        return nullptr;
    }
    klog("[MALI] G610 id=%x csf=%x AS=%x IRQ ready\n", device.features.id, device.features.csf,
         device.features.spaces);
    if (!device.boot()) {
        if (!device.disconnect() || g610::reset(device.regs, kpi_IODelay) != g610::Start::Ready)
            klog("[MALI] could not quiesce GPU, reservation retained\n");
        return nullptr;
    }
    return &device;
}

} // namespace malum::rk3588
